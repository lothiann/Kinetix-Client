#include <game/client/components/kinetix/aimbot.h>

#include <base/color.h>
#include <base/dbg.h>
#include <base/math.h>
#include <stdlib.h>
#include <base/vmath.h>
#include <engine/graphics.h>
#include <engine/shared/config.h>
#include <game/client/gameclient.h>
#include <game/client/components/kinetix/kinetix_internal.h>
#include <game/client/components/kinetix/kinetix_lines.h>
#include <game/client/prediction/entities/character.h>
#include <game/client/prediction/gameworld.h>
#include <game/collision.h>
#include <game/mapitems.h>
#include <game/tuning.h>
#include <generated/protocol.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

// Canonical DDNet 6-bit input counter transitions:
//   press   even -> next odd, odd -> next odd (release + press edge)
//   release odd -> next even, even -> unchanged
//   hold    odd kept in place, even -> next odd (a press)
static inline int KxTbFirePress(int Fire) { return ((Fire + 1) | 1) & INPUT_STATE_MASK; }
static inline int KxTbFireRelease(int Fire) { return (Fire + 1) & (INPUT_STATE_MASK & ~1); }
static inline int KxTbFireHold(int Fire) { return (Fire | 1) & INPUT_STATE_MASK; }

// Solve the grenade/target interception against CalcPos's parabola. For a
// horizontal travel distance X and u = tan(angle):
//   Y = X*u + Curvature/10000 * X^2 * (1 + u^2)
// This is a quadratic in u. Target motion is led separately using its
// simulated per-second velocity; projectile flight is not limited to a fixed
// number of prediction ticks.
static bool KxPredictGrenadeIntercept(const vec2 *pTargetPositions, int NumTicks, const vec2 &From, float Speed, float Curvature, const vec2 &TargetOffset, vec2 &OutTarget, vec2 &OutAimVector, float &OutFlightTicks)
{
	if(!pTargetPositions || NumTicks <= 0 || Speed <= 1.0f)
		return false;

	constexpr float MuzzleOffset = CCharacterCore::PhysicalSize() * 0.75f;
	const vec2 TargetVelocity = (pTargetPositions[1] - pTargetPositions[0]) * (float)SERVER_TICK_SPEED;
	const float CurvatureFactor = Curvature / 10000.0f;
	float FlightTime = distance(From, pTargetPositions[0] + TargetOffset) / Speed;
	vec2 Direction = normalize(pTargetPositions[0] + TargetOffset - From);

	for(int Iter = 0; Iter < 8; ++Iter)
	{
		const vec2 Target = pTargetPositions[0] + TargetVelocity * FlightTime + TargetOffset;
		vec2 Relative = Target - From - Direction * MuzzleOffset;
		const float Horizontal = fabsf(Relative.x);
		if(Horizontal < 0.001f)
			return false;

		float TanAngle;
		if(fabsf(CurvatureFactor) < 0.000001f)
			TanAngle = Relative.y / Horizontal;
		else
		{
			const float A = CurvatureFactor * Horizontal * Horizontal;
			const float B = Horizontal;
			const float C = A - Relative.y;
			const float Discriminant = B * B - 4.0f * A * C;
			if(Discriminant < 0.0f)
				return false;

			const float Root = sqrtf(Discriminant);
			const float TanLow = (-B + Root) / (2.0f * A);
			const float TanHigh = (-B - Root) / (2.0f * A);
			TanAngle = fabsf(TanLow) <= fabsf(TanHigh) ? TanLow : TanHigh;
		}

		const float CosAngle = 1.0f / sqrtf(1.0f + TanAngle * TanAngle);
		const float SignX = Relative.x < 0.0f ? -1.0f : 1.0f;
		Direction = vec2(SignX * CosAngle, TanAngle * CosAngle);
		const float NewFlightTime = Horizontal / (Speed * CosAngle);
		if(fabsf(NewFlightTime - FlightTime) < 0.0001f)
		{
			FlightTime = NewFlightTime;
			break;
		}
		FlightTime = NewFlightTime;
	}

	OutFlightTicks = FlightTime * (float)SERVER_TICK_SPEED;
	OutTarget = pTargetPositions[0] + TargetVelocity * FlightTime + TargetOffset;
	OutAimVector = Direction * (MuzzleOffset + Speed * FlightTime);
	return true;
}

static bool KxTraceSolid(const CCollision *pCollision, const vec2 &From, const vec2 &To, vec2 *pHitPos = nullptr);
static int KxEntityModeFromTile(int Tile);

static bool KxGrenadePathVisible(const CCollision *pCollision, const vec2 &From, const vec2 &AimVector, float Speed, float Curvature, float FlightTicks)
{
	if(!pCollision || length_squared(AimVector) < 0.001f)
		return false;

	const vec2 Direction = normalize(AimVector);
	const vec2 Start = From + Direction * (CCharacterCore::PhysicalSize() * 0.75f);
	const int Steps = std::max(1, (int)ceilf(FlightTicks * 2.0f));
	vec2 Previous = Start;
	for(int i = 1; i <= Steps; ++i)
	{
		const float Ticks = FlightTicks * i / (float)Steps;
		const float SpeedTime = Speed * Ticks / (float)SERVER_TICK_SPEED;
		const vec2 Current = Start + Direction * SpeedTime +
			vec2(0.0f, Curvature / 10000.0f * SpeedTime * SpeedTime);
		vec2 HitPos;
		if(KxTraceSolid(pCollision, Previous, Current, &HitPos))
			return false;
		Previous = Current;
	}
	return true;
}

// Visit the first engine sample in each map tile touched by a segment. The
// sample schedule and tile rounding match DDNet's IntersectLine family; binary
// search skips the remaining samples in a tile without changing corner gaps.
template<typename TVisitor>
static bool KxWalkLineTiles(const CCollision *pCollision, const vec2 &From, const vec2 &To, TVisitor &&Visitor)
{
	if(!pCollision)
		return false;
	const float Distance = distance(From, To);
	const int End = (int)(Distance + 1.0f);
	const auto Sample = [&](int i) { return mix(From, To, i / (float)End); };
	const int Width = pCollision->GetWidth();
	const int Height = pCollision->GetHeight();
	if(Width <= 0 || Height <= 0)
	{
		for(int i = 0; i <= End; ++i)
		{
			const vec2 Pos = Sample(i);
			if(Visitor(Pos, round_to_int(Pos.x), round_to_int(Pos.y)))
				return true;
		}
		return false;
	}
	const auto TileXAt = [&](int i) { return std::clamp(round_to_int(Sample(i).x) / 32, 0, Width - 1); };
	const auto TileYAt = [&](int i) { return std::clamp(round_to_int(Sample(i).y) / 32, 0, Height - 1); };
	int OffsetX = 0;
	int OffsetY = 0;
	ThroughOffset(From, To, &OffsetX, &OffsetY);
	const int EdgeThresholdX = OffsetX > 0 ? 0 : Width * 32;
	const int EdgeThresholdY = OffsetY > 0 ? 0 : Height * 32;
	const int FromPixelX = round_to_int(From.x);
	const int ToPixelX = round_to_int(To.x);
	const int FromPixelY = round_to_int(From.y);
	const int ToPixelY = round_to_int(To.y);
	const bool TrackOffsetEdgeX = Width > 1 && OffsetX != 0 &&
		std::min(FromPixelX, ToPixelX) <= EdgeThresholdX && std::max(FromPixelX, ToPixelX) >= EdgeThresholdX;
	const bool TrackOffsetEdgeY = Height > 1 && OffsetY != 0 &&
		std::min(FromPixelY, ToPixelY) <= EdgeThresholdY && std::max(FromPixelY, ToPixelY) >= EdgeThresholdY;
	const auto OffsetEdgeXAt = [&](int i) {
		const int Pixel = round_to_int(Sample(i).x);
		return OffsetX > 0 ? Pixel >= 0 : Pixel >= Width * 32;
	};
	const auto OffsetEdgeYAt = [&](int i) {
		const int Pixel = round_to_int(Sample(i).y);
		return OffsetY > 0 ? Pixel >= 0 : Pixel >= Height * 32;
	};
	const auto FirstDifferent = [&](const auto &TileAt, auto CurrentTile, int i) {
		int Low = i + 1;
		int High = End + 1;
		if(Low > End || TileAt(End) == CurrentTile)
			return End + 1;
		while(Low < High)
		{
			const int Mid = Low + (High - Low) / 2;
			if(Mid <= End && TileAt(Mid) != CurrentTile)
				High = Mid;
			else
				Low = Mid + 1;
		}
		return Low;
	};

	for(int i = 0; i <= End;)
	{
		const vec2 Pos = Sample(i);
		if(Visitor(Pos, round_to_int(Pos.x), round_to_int(Pos.y)))
			return true;
		const int TileX = TileXAt(i);
		const int TileY = TileYAt(i);
		int NextX = FirstDifferent(TileXAt, TileX, i);
		int NextY = FirstDifferent(TileYAt, TileY, i);
		if(TrackOffsetEdgeX)
			NextX = std::min(NextX, FirstDifferent(OffsetEdgeXAt, OffsetEdgeXAt(i), i));
		if(TrackOffsetEdgeY)
			NextY = std::min(NextY, FirstDifferent(OffsetEdgeYAt, OffsetEdgeYAt(i), i));
		i = std::min(NextX, NextY);
	}
	return false;
}

// Map hook collision, including through tiles. Teleport checks in DDNet's
// IntersectLineTeleHook are opt-in through a non-null tele-number output; all
// AimBot callers use nullptr, so this matches their current behavior.
static bool KxTraceHook(const CCollision *pCollision, const vec2 &From, const vec2 &To, vec2 *pHitPos = nullptr, int *pHitTile = nullptr)
{
	int OffsetX = 0;
	int OffsetY = 0;
	ThroughOffset(From, To, &OffsetX, &OffsetY);
	int HitTile = 0;
	const bool Hit = KxWalkLineTiles(pCollision, From, To, [&](const vec2 &Pos, int X, int Y) {
		if(pCollision->CheckPoint(X, Y))
		{
			if(pCollision->IsThrough(X, Y, OffsetX, OffsetY, From, To))
				return false;
			HitTile = pCollision->GetCollisionAt(X, Y);
		}
		else if(pCollision->IsHookBlocker(X, Y, From, To))
			HitTile = TILE_NOHOOK;
		if(HitTile && pHitPos)
			*pHitPos = Pos;
		return HitTile != 0;
	});
	if(pHitTile)
		*pHitTile = Hit ? HitTile : 0;
	if(!Hit && pHitPos)
		*pHitPos = To;
	return Hit;
}

static bool KxTraceSolid(const CCollision *pCollision, const vec2 &From, const vec2 &To, vec2 *pHitPos)
{
	const bool Hit = KxWalkLineTiles(pCollision, From, To, [&](const vec2 &Pos, int X, int Y) {
		if(!pCollision->CheckPoint(X, Y))
			return false;
		if(pHitPos)
			*pHitPos = Pos;
		return true;
	});
	if(!Hit && pHitPos)
		*pHitPos = To;
	return Hit;
}

static bool KxTraceEntity(const CCollision *pCollision, const vec2 &From, const vec2 &To, int EntityMode, vec2 *pHitPos = nullptr, int *pHitTileX = nullptr, int *pHitTileY = nullptr)
{
	if(!pCollision || pCollision->GetWidth() <= 0 || pCollision->GetHeight() <= 0)
	{
		if(pHitPos)
			*pHitPos = To;
		if(pHitTileX)
			*pHitTileX = -1;
		if(pHitTileY)
			*pHitTileY = -1;
		return false;
	}
	int HitX = -1;
	int HitY = -1;
	const bool Hit = KxWalkLineTiles(pCollision, From, To, [&](const vec2 &Pos, int X, int Y) {
		const int TileX = std::clamp(round_to_int(Pos.x) / 32, 0, pCollision->GetWidth() - 1);
		const int TileY = std::clamp(round_to_int(Pos.y) / 32, 0, pCollision->GetHeight() - 1);
		if(KxEntityModeFromTile(pCollision->GetIndex(TileX, TileY)) != EntityMode)
			return false;
		HitX = TileX;
		HitY = TileY;
		if(pHitPos)
			*pHitPos = Pos;
		return true;
	});
	if(pHitTileX)
		*pHitTileX = Hit ? HitX : -1;
	if(pHitTileY)
		*pHitTileY = Hit ? HitY : -1;
	if(!Hit && pHitPos)
		*pHitPos = To;
	return Hit;
}

// Detect only the discrete diagonal transition between the two open tiles in
// the .# / #. stencil. Mirrored corners and rays that step through either
// orthogonal side tile are deliberately not accepted.
static bool KxEdgeScannerTrace(const CCollision *pCollision, const vec2 &From, const vec2 &To, const vec2 &Corner)
{
	if(!pCollision || pCollision->GetWidth() <= 1 || pCollision->GetHeight() <= 1)
		return false;

	const float Distance = distance(From, To);
	const int End = (int)Distance + 1;
	if(End <= 0)
		return false;

	const int CornerSample = round_to_int(distance(From, Corner) / Distance * End);
	const int Begin = std::max(0, CornerSample - 4);
	const int Finish = std::min(End, CornerSample + 4);
	int PrevX = -1;
	int PrevY = -1;
	for(int i = Begin; i <= Finish; ++i)
	{
		const float a = i / (float)End;
		const vec2 Pos = mix(From, To, a);
		const int X = round_to_int(Pos.x) / 32;
		const int Y = round_to_int(Pos.y) / 32;
		if(PrevX >= 0)
		{
			const int StepX = X - PrevX;
			const int StepY = Y - PrevY;
			if((StepX == 1 || StepX == -1) && (StepY == 1 || StepY == -1))
			{
				const int OtherX = PrevX + StepX;
				const int OtherY = PrevY + StepY;
				if(PrevX >= 0 && PrevY >= 0 && OtherX >= 0 && OtherY >= 0 &&
					PrevX < pCollision->GetWidth() && OtherX < pCollision->GetWidth() &&
					PrevY < pCollision->GetHeight() && OtherY < pCollision->GetHeight())
				{
					const bool FromOpen = !pCollision->IsSolid(PrevX * 32 + 16, PrevY * 32 + 16);
					const bool SideXBlocked = pCollision->IsSolid(OtherX * 32 + 16, PrevY * 32 + 16);
					const bool SideYBlocked = pCollision->IsSolid(PrevX * 32 + 16, OtherY * 32 + 16);
					const bool ToOpen = !pCollision->IsSolid(OtherX * 32 + 16, OtherY * 32 + 16);
					if(FromOpen && SideXBlocked && SideYBlocked && ToOpen)
						return true;
				}
			}
		}
		PrevX = X;
		PrevY = Y;
	}
	return false;
}

// Find an aim point inside the target tee hitbox whose quantized input ray
// actually crosses the allowed diagonal gap. No hook simulation or tuning
// values are involved; this is shared by every weapon's target scan.
static bool KxIsDiagonalGapCorner(const CCollision *pCollision, int TileX, int TileY)
{
	if(!pCollision || TileX <= 0 || TileY <= 0 || TileX >= pCollision->GetWidth() || TileY >= pCollision->GetHeight())
		return false;
	const bool NW = !pCollision->IsSolid((TileX - 1) * 32 + 16, (TileY - 1) * 32 + 16);
	const bool NE = !pCollision->IsSolid(TileX * 32 + 16, (TileY - 1) * 32 + 16);
	const bool SW = !pCollision->IsSolid((TileX - 1) * 32 + 16, TileY * 32 + 16);
	const bool SE = !pCollision->IsSolid(TileX * 32 + 16, TileY * 32 + 16);
	return (NW && SE && !NE && !SW) || (NE && SW && !NW && !SE);
}

template<typename TTraceHook>
static bool KxFindEdgeScannerPoint(const CCollision *pCollision, const vec2 &From, const vec2 &Target, float MaxRange, TTraceHook &&TraceHook, vec2 &OutPoint)
{
	if(!pCollision || pCollision->GetWidth() <= 1 || pCollision->GetHeight() <= 1)
		return false;

	constexpr float HitRadius = CCharacterCore::PhysicalSize() - 1.0f;
	const vec2 ToTarget = Target - From;
	const float TargetDistance = length(ToTarget);
	if(TargetDistance < 1.0f)
		return false;
	const float RadiusSq = HitRadius * HitRadius;
	const vec2 TargetDir = ToTarget / TargetDistance;
	const float ScanDistance = std::min(TargetDistance + HitRadius, std::max(0.0f, MaxRange));
	if(ScanDistance < 1.0f)
		return false;

	// A usable corner can be anywhere before the target, not just beside the
	// target. Walk a narrow corridor around the segment at 16 px intervals. Any
	// corner whose ray reaches the target hitbox is within HitRadius of that
	// segment; the extra 8 px covers the half-step to the nearest probe.
	constexpr float ProbeStep = 16.0f;
	const float ProbeRadius = HitRadius + ProbeStep * 0.5f;
	const int NumProbes = (int)ceilf(ScanDistance / ProbeStep);
	int RecentGapCorners[128];
	std::fill(std::begin(RecentGapCorners), std::end(RecentGapCorners), -1);
	int RecentGapCornerCount = 0;
	int NextRecentGapCorner = 0;
	for(int ProbeIndex = 0; ProbeIndex <= NumProbes; ++ProbeIndex)
	{
		const float AlongProbe = std::min((float)ProbeIndex * ProbeStep, ScanDistance);
		const vec2 Probe = From + TargetDir * AlongProbe;
		const int MinTileX = std::max(1, (int)floorf((Probe.x - ProbeRadius) / 32.0f));
		const int MaxTileX = std::min(pCollision->GetWidth() - 1, (int)ceilf((Probe.x + ProbeRadius) / 32.0f));
		const int MinTileY = std::max(1, (int)floorf((Probe.y - ProbeRadius) / 32.0f));
		const int MaxTileY = std::min(pCollision->GetHeight() - 1, (int)ceilf((Probe.y + ProbeRadius) / 32.0f));

		for(int TileY = MinTileY; TileY <= MaxTileY; ++TileY)
		{
		for(int TileX = MinTileX; TileX <= MaxTileX; ++TileX)
		{
			if(!KxIsDiagonalGapCorner(pCollision, TileX, TileY))
				continue;
			const int CornerKey = TileY * pCollision->GetWidth() + TileX;
			bool AlreadyScanned = false;
			for(int RecentIndex = 0; RecentIndex < RecentGapCornerCount; ++RecentIndex)
			{
				if(RecentGapCorners[RecentIndex] == CornerKey)
				{
					AlreadyScanned = true;
					break;
				}
			}
			if(AlreadyScanned)
				continue;
			RecentGapCorners[NextRecentGapCorner] = CornerKey;
			NextRecentGapCorner = (NextRecentGapCorner + 1) % (int)std::size(RecentGapCorners);
			RecentGapCornerCount = std::min(RecentGapCornerCount + 1, (int)std::size(RecentGapCorners));
			const vec2 Corner((float)TileX * 32.0f, (float)TileY * 32.0f);
				const vec2 FromCorner = Corner - From;
				const float AlongCenter = dot(FromCorner, TargetDir);
				if(AlongCenter < 0.0f || AlongCenter > ScanDistance)
					continue;
				const vec2 CenterProjection = From + TargetDir * AlongCenter;
				if(length_squared(Corner - CenterProjection) > ProbeRadius * ProbeRadius)
					continue;

				vec2 Dir = FromCorner;
				const float CornerDistance = length(Dir);
				if(CornerDistance < 1.0f)
					continue;
				Dir /= CornerDistance;
				const float Along = dot(Target - From, Dir);
				if(Along <= CornerDistance || Along > TargetDistance + HitRadius)
					continue;
				const vec2 Projected = From + Dir * Along;
				if(length_squared(Projected - Target) >= RadiusSq)
					continue;

				// SnapInput sends integer aim offsets. Scan nearby quantized rays
				// around the geometric corner ray and validate each actual path.
				const vec2 BaseOffset((float)(int)(Projected.x - From.x), (float)(int)(Projected.y - From.y));
				for(int Ring = 0; Ring <= 3; ++Ring)
				{
					const int Rays = Ring == 0 ? 1 : 16;
					for(int Ray = 0; Ray < Rays; ++Ray)
					{
						const float Angle = 2.0f * pi * Ray / Rays;
						const vec2 Nudge = Ring == 0 ? vec2(0, 0) :
							vec2((float)round_to_int(cosf(Angle) * Ring), (float)round_to_int(sinf(Angle) * Ring));
						const vec2 Candidate = From + BaseOffset + Nudge;
						if(length_squared(Candidate - Target) >= RadiusSq || length_squared(Candidate - From) > MaxRange * MaxRange)
							continue;
						if(!KxEdgeScannerTrace(pCollision, From, Candidate, Corner))
							continue;
						if(TraceHook(pCollision, From, Candidate))
							continue;

						OutPoint = Candidate;
						return true;
					}
				}
			}
		}
	}
	return false;
}

// Find the nearest point on the target hitbox along the current aim direction.
// This exact centerline test catches a zero-width diagonal tile gap without
// searching nearby angles first.
static bool KxFindAimRayHitPoint(const vec2 &From, const vec2 &AimDir, const vec2 &Target, float HitRadius, float MaxRange, vec2 &OutPoint)
{
	const float AimLenSq = length_squared(AimDir);
	if(AimLenSq < 0.000001f)
		return false;
	const vec2 Direction = AimDir / sqrtf(AimLenSq);
	const float AlongCenter = dot(Target - From, Direction);
	if(AlongCenter <= 0.0f)
		return false;
	const float PerpendicularSq = length_squared(Target - From) - AlongCenter * AlongCenter;
	const float ChordSq = HitRadius * HitRadius - PerpendicularSq;
	if(ChordSq <= 0.0f)
		return false;
	const float AlongHitbox = AlongCenter - sqrtf(ChordSq);
	if(AlongHitbox < 0.0f || AlongHitbox > MaxRange)
		return false;
	OutPoint = From + Direction * AlongHitbox;
	return true;
}

static bool KxAimScoreIsBetter(int Priority, float Score, float DistanceSq, float BestScore, float BestDistanceSq)
{
	if(Score < BestScore)
		return true;
	return Priority == 0 && Score == BestScore && DistanceSq < BestDistanceSq;
}

static bool KxAngularTargetPossible(const vec2 &From, const vec2 &AimDir, const vec2 &Target, float HitRadius, int Priority, float BestScore)
{
	if(Priority != 0 || BestScore >= 1e17f)
		return true;
	const float AimLenSq = length_squared(AimDir);
	const float TargetLenSq = length_squared(Target - From);
	if(AimLenSq < 0.000001f || TargetLenSq <= 0.0f)
		return true;
	const float TargetDist = sqrtf(TargetLenSq);
	if(TargetDist <= HitRadius)
		return BestScore >= 0.0f;
	const float Cross = AimDir.x * (Target.y - From.y) - AimDir.y * (Target.x - From.x);
	const float Dot = AimDir.x * (Target.x - From.x) + AimDir.y * (Target.y - From.y);
	const float CenterAngle = atan2f(fabsf(Cross), Dot);
	const float ConeHalf = asinf(std::min(1.0f, HitRadius / TargetDist));
	return std::max(0.0f, CenterAngle - ConeHalf) <= BestScore;
}

// v1.56.255: per-weapon cvar tables — one entry per weapon, same order as
// m_AimBotWeapons (hammer, pistol, shotgun, grenade, laser, ninja, hook) and
// m_TriggerBotWeapons (same minus hook). Used by SyncSavedSettings().
struct KxAbCvars
{
	int *pEnabled;
	int *pFov;
	int *pRadius;
	int *pRaycastShow;
	int *pUseAngle;
	int *pJitter;
	int *pAimMode;
	int *pTeam;
	int *pFriend;
	int *pDummy;
	int *pClanmate;
	int *pTargetsFilter;
	char *pTargetsIds;
	int *pFreeze;
	int *pFngFreeze;
	int *pAutoSwitch;
	int *pPriority;
	int *pSilent;
	int *pSmoothSpeed;
	int *pSmoothCenterSnap;
	int *pOffWhileFreeze;
};

static const KxAbCvars s_aAbCvars[] = {
	{&g_Config.m_KxAbHammerEnabled, &g_Config.m_KxAbHammerFov, &g_Config.m_KxAbHammerRadius,
		&g_Config.m_KxAbHammerRaycastShow, &g_Config.m_KxAbHammerUseAngle,
		&g_Config.m_KxAbHammerJitter, &g_Config.m_KxAbHammerAimMode,
		&g_Config.m_KxAbHammerTeam, &g_Config.m_KxAbHammerFriend, &g_Config.m_KxAbHammerDummy,
		&g_Config.m_KxAbHammerClanmate, &g_Config.m_KxAbHammerTargetsFilter, g_Config.m_KxAbHammerTargetsIds,
		&g_Config.m_KxAbHammerFreeze, &g_Config.m_KxAbHammerFngFreeze, &g_Config.m_KxAbHammerAutoSwitch, &g_Config.m_KxAbHammerPriority,
		&g_Config.m_KxAbHammerSilent, &g_Config.m_KxAbHammerSmoothSpeed,
		&g_Config.m_KxAbHammerSmoothCenterSnap, &g_Config.m_KxAbHammerOffWhileFreeze},
	{&g_Config.m_KxAbPistolEnabled, &g_Config.m_KxAbPistolFov, &g_Config.m_KxAbPistolRadius,
		&g_Config.m_KxAbPistolRaycastShow, &g_Config.m_KxAbPistolUseAngle,
		&g_Config.m_KxAbPistolJitter, &g_Config.m_KxAbPistolAimMode,
		&g_Config.m_KxAbPistolTeam, &g_Config.m_KxAbPistolFriend, &g_Config.m_KxAbPistolDummy,
		&g_Config.m_KxAbPistolClanmate, &g_Config.m_KxAbPistolTargetsFilter, g_Config.m_KxAbPistolTargetsIds,
		&g_Config.m_KxAbPistolFreeze, &g_Config.m_KxAbPistolFngFreeze, &g_Config.m_KxAbPistolAutoSwitch, &g_Config.m_KxAbPistolPriority,
		&g_Config.m_KxAbPistolSilent, &g_Config.m_KxAbPistolSmoothSpeed,
		&g_Config.m_KxAbPistolSmoothCenterSnap, &g_Config.m_KxAbPistolOffWhileFreeze},
	{&g_Config.m_KxAbShotgunEnabled, &g_Config.m_KxAbShotgunFov, &g_Config.m_KxAbShotgunRadius,
		&g_Config.m_KxAbShotgunRaycastShow, &g_Config.m_KxAbShotgunUseAngle,
		&g_Config.m_KxAbShotgunJitter, &g_Config.m_KxAbShotgunAimMode,
		&g_Config.m_KxAbShotgunTeam, &g_Config.m_KxAbShotgunFriend, &g_Config.m_KxAbShotgunDummy,
		&g_Config.m_KxAbShotgunClanmate, &g_Config.m_KxAbShotgunTargetsFilter, g_Config.m_KxAbShotgunTargetsIds,
		&g_Config.m_KxAbShotgunFreeze, &g_Config.m_KxAbShotgunFngFreeze, &g_Config.m_KxAbShotgunAutoSwitch, &g_Config.m_KxAbShotgunPriority,
		&g_Config.m_KxAbShotgunSilent, &g_Config.m_KxAbShotgunSmoothSpeed,
		&g_Config.m_KxAbShotgunSmoothCenterSnap, &g_Config.m_KxAbShotgunOffWhileFreeze},
	{&g_Config.m_KxAbGrenadeEnabled, &g_Config.m_KxAbGrenadeFov, &g_Config.m_KxAbGrenadeRadius,
		&g_Config.m_KxAbGrenadeRaycastShow, &g_Config.m_KxAbGrenadeUseAngle,
		&g_Config.m_KxAbGrenadeJitter, &g_Config.m_KxAbGrenadeAimMode,
		&g_Config.m_KxAbGrenadeTeam, &g_Config.m_KxAbGrenadeFriend, &g_Config.m_KxAbGrenadeDummy,
		&g_Config.m_KxAbGrenadeClanmate, &g_Config.m_KxAbGrenadeTargetsFilter, g_Config.m_KxAbGrenadeTargetsIds,
		&g_Config.m_KxAbGrenadeFreeze, &g_Config.m_KxAbGrenadeFngFreeze, &g_Config.m_KxAbGrenadeAutoSwitch, &g_Config.m_KxAbGrenadePriority,
		&g_Config.m_KxAbGrenadeSilent, &g_Config.m_KxAbGrenadeSmoothSpeed,
		&g_Config.m_KxAbGrenadeSmoothCenterSnap, &g_Config.m_KxAbGrenadeOffWhileFreeze},
	{&g_Config.m_KxAbLaserEnabled, &g_Config.m_KxAbLaserFov, &g_Config.m_KxAbLaserRadius,
		&g_Config.m_KxAbLaserRaycastShow, &g_Config.m_KxAbLaserUseAngle,
		&g_Config.m_KxAbLaserJitter, &g_Config.m_KxAbLaserAimMode,
		&g_Config.m_KxAbLaserTeam, &g_Config.m_KxAbLaserFriend, &g_Config.m_KxAbLaserDummy,
		&g_Config.m_KxAbLaserClanmate, &g_Config.m_KxAbLaserTargetsFilter, g_Config.m_KxAbLaserTargetsIds,
		&g_Config.m_KxAbLaserFreeze, &g_Config.m_KxAbLaserFngFreeze, &g_Config.m_KxAbLaserAutoSwitch, &g_Config.m_KxAbLaserPriority,
		&g_Config.m_KxAbLaserSilent, &g_Config.m_KxAbLaserSmoothSpeed,
		&g_Config.m_KxAbLaserSmoothCenterSnap, &g_Config.m_KxAbLaserOffWhileFreeze},
	{&g_Config.m_KxAbNinjaEnabled, &g_Config.m_KxAbNinjaFov, &g_Config.m_KxAbNinjaRadius,
		&g_Config.m_KxAbNinjaRaycastShow, &g_Config.m_KxAbNinjaUseAngle,
		&g_Config.m_KxAbNinjaJitter, &g_Config.m_KxAbNinjaAimMode,
		&g_Config.m_KxAbNinjaTeam, &g_Config.m_KxAbNinjaFriend, &g_Config.m_KxAbNinjaDummy,
		&g_Config.m_KxAbNinjaClanmate, &g_Config.m_KxAbNinjaTargetsFilter, g_Config.m_KxAbNinjaTargetsIds,
		&g_Config.m_KxAbNinjaFreeze, &g_Config.m_KxAbNinjaFngFreeze, &g_Config.m_KxAbNinjaAutoSwitch, &g_Config.m_KxAbNinjaPriority,
		&g_Config.m_KxAbNinjaSilent, &g_Config.m_KxAbNinjaSmoothSpeed,
		&g_Config.m_KxAbNinjaSmoothCenterSnap, &g_Config.m_KxAbNinjaOffWhileFreeze},
	{&g_Config.m_KxAbTeeHookEnabled, &g_Config.m_KxAbTeeHookFov, &g_Config.m_KxAbTeeHookRadius,
		&g_Config.m_KxAbTeeHookRaycastShow, &g_Config.m_KxAbTeeHookUseAngle,
		&g_Config.m_KxAbTeeHookJitter, &g_Config.m_KxAbTeeHookAimMode,
		&g_Config.m_KxAbTeeHookTeam, &g_Config.m_KxAbTeeHookFriend, &g_Config.m_KxAbTeeHookDummy,
		&g_Config.m_KxAbTeeHookClanmate, &g_Config.m_KxAbTeeHookTargetsFilter, g_Config.m_KxAbTeeHookTargetsIds,
		&g_Config.m_KxAbTeeHookFreeze, &g_Config.m_KxAbTeeHookFngFreeze, &g_Config.m_KxAbTeeHookAutoSwitch, &g_Config.m_KxAbTeeHookPriority,
		&g_Config.m_KxAbTeeHookSilent, &g_Config.m_KxAbTeeHookSmoothSpeed,
		&g_Config.m_KxAbTeeHookSmoothCenterSnap, &g_Config.m_KxAbTeeHookOffWhileFreeze},
};

// v1.56.292: pTrigger removed — the Trigger fire/hook dropdown is gone
// (weapons 0..5 always fire, index 6 = Hook always hooks).
struct KxTbCvars
{
	int *pEnabled;
	int *pTriggerMode;
	int *pFov;
	int *pRadius;
	int *pRaycastShow;
	int *pTeam;
	int *pFriend;
	int *pDummy;
	int *pClanmate;
	int *pTargetsFilter;
	char *pTargetsIds;
	int *pFreeze;
	int *pFngFreeze;
	int *pAutoSwitch;
	int *pPriority;
	int *pLatency;
	int *pLatencyMin;
	int *pUseSilentAB;
	int *pOffWhileFreeze;
};

static const KxTbCvars s_aTbCvars[] = {
	{&g_Config.m_KxTbHammerEnabled, &g_Config.m_KxTbHammerTriggerMode,
		&g_Config.m_KxTbHammerFov, &g_Config.m_KxTbHammerRadius,
		&g_Config.m_KxTbHammerRaycastShow,
		&g_Config.m_KxTbHammerTeam, &g_Config.m_KxTbHammerFriend, &g_Config.m_KxTbHammerDummy,
		&g_Config.m_KxTbHammerClanmate, &g_Config.m_KxTbHammerTargetsFilter, g_Config.m_KxTbHammerTargetsIds,
		&g_Config.m_KxTbHammerFreeze, &g_Config.m_KxTbHammerFngFreeze, &g_Config.m_KxTbHammerAutoSwitch, &g_Config.m_KxTbHammerPriority, &g_Config.m_KxTbHammerLatency, &g_Config.m_KxTbHammerLatencyMin, &g_Config.m_KxTbHammerUseSilentAB, &g_Config.m_KxTbHammerOffWhileFreeze},
	{&g_Config.m_KxTbPistolEnabled, &g_Config.m_KxTbPistolTriggerMode,
		&g_Config.m_KxTbPistolFov, &g_Config.m_KxTbPistolRadius,
		&g_Config.m_KxTbPistolRaycastShow,
		&g_Config.m_KxTbPistolTeam, &g_Config.m_KxTbPistolFriend, &g_Config.m_KxTbPistolDummy,
		&g_Config.m_KxTbPistolClanmate, &g_Config.m_KxTbPistolTargetsFilter, g_Config.m_KxTbPistolTargetsIds,
		&g_Config.m_KxTbPistolFreeze, &g_Config.m_KxTbPistolFngFreeze, &g_Config.m_KxTbPistolAutoSwitch, &g_Config.m_KxTbPistolPriority, &g_Config.m_KxTbPistolLatency, &g_Config.m_KxTbPistolLatencyMin, &g_Config.m_KxTbPistolUseSilentAB, &g_Config.m_KxTbPistolOffWhileFreeze},
	{&g_Config.m_KxTbShotgunEnabled, &g_Config.m_KxTbShotgunTriggerMode,
		&g_Config.m_KxTbShotgunFov, &g_Config.m_KxTbShotgunRadius,
		&g_Config.m_KxTbShotgunRaycastShow,
		&g_Config.m_KxTbShotgunTeam, &g_Config.m_KxTbShotgunFriend, &g_Config.m_KxTbShotgunDummy,
		&g_Config.m_KxTbShotgunClanmate, &g_Config.m_KxTbShotgunTargetsFilter, g_Config.m_KxTbShotgunTargetsIds,
		&g_Config.m_KxTbShotgunFreeze, &g_Config.m_KxTbShotgunFngFreeze, &g_Config.m_KxTbShotgunAutoSwitch, &g_Config.m_KxTbShotgunPriority, &g_Config.m_KxTbShotgunLatency, &g_Config.m_KxTbShotgunLatencyMin, &g_Config.m_KxTbShotgunUseSilentAB, &g_Config.m_KxTbShotgunOffWhileFreeze},
	{&g_Config.m_KxTbGrenadeEnabled, &g_Config.m_KxTbGrenadeTriggerMode,
		&g_Config.m_KxTbGrenadeFov, &g_Config.m_KxTbGrenadeRadius,
		&g_Config.m_KxTbGrenadeRaycastShow,
		&g_Config.m_KxTbGrenadeTeam, &g_Config.m_KxTbGrenadeFriend, &g_Config.m_KxTbGrenadeDummy,
		&g_Config.m_KxTbGrenadeClanmate, &g_Config.m_KxTbGrenadeTargetsFilter, g_Config.m_KxTbGrenadeTargetsIds,
		&g_Config.m_KxTbGrenadeFreeze, &g_Config.m_KxTbGrenadeFngFreeze, &g_Config.m_KxTbGrenadeAutoSwitch, &g_Config.m_KxTbGrenadePriority, &g_Config.m_KxTbGrenadeLatency, &g_Config.m_KxTbGrenadeLatencyMin, &g_Config.m_KxTbGrenadeUseSilentAB, &g_Config.m_KxTbGrenadeOffWhileFreeze},
	{&g_Config.m_KxTbLaserEnabled, &g_Config.m_KxTbLaserTriggerMode,
		&g_Config.m_KxTbLaserFov, &g_Config.m_KxTbLaserRadius,
		&g_Config.m_KxTbLaserRaycastShow,
		&g_Config.m_KxTbLaserTeam, &g_Config.m_KxTbLaserFriend, &g_Config.m_KxTbLaserDummy,
		&g_Config.m_KxTbLaserClanmate, &g_Config.m_KxTbLaserTargetsFilter, g_Config.m_KxTbLaserTargetsIds,
		&g_Config.m_KxTbLaserFreeze, &g_Config.m_KxTbLaserFngFreeze, &g_Config.m_KxTbLaserAutoSwitch, &g_Config.m_KxTbLaserPriority, &g_Config.m_KxTbLaserLatency, &g_Config.m_KxTbLaserLatencyMin, &g_Config.m_KxTbLaserUseSilentAB, &g_Config.m_KxTbLaserOffWhileFreeze},
	{&g_Config.m_KxTbNinjaEnabled, &g_Config.m_KxTbNinjaTriggerMode,
		&g_Config.m_KxTbNinjaFov, &g_Config.m_KxTbNinjaRadius,
		&g_Config.m_KxTbNinjaRaycastShow,
		&g_Config.m_KxTbNinjaTeam, &g_Config.m_KxTbNinjaFriend, &g_Config.m_KxTbNinjaDummy,
		&g_Config.m_KxTbNinjaClanmate, &g_Config.m_KxTbNinjaTargetsFilter, g_Config.m_KxTbNinjaTargetsIds,
		&g_Config.m_KxTbNinjaFreeze, &g_Config.m_KxTbNinjaFngFreeze, &g_Config.m_KxTbNinjaAutoSwitch, &g_Config.m_KxTbNinjaPriority, &g_Config.m_KxTbNinjaLatency, &g_Config.m_KxTbNinjaLatencyMin, &g_Config.m_KxTbNinjaUseSilentAB, &g_Config.m_KxTbNinjaOffWhileFreeze},
	// v1.56.292: Hook (index 6) — the Hook trigger channel.
	{&g_Config.m_KxTbTeeHookEnabled, &g_Config.m_KxTbTeeHookTriggerMode,
		&g_Config.m_KxTbTeeHookFov, &g_Config.m_KxTbTeeHookRadius,
		&g_Config.m_KxTbTeeHookRaycastShow,
		&g_Config.m_KxTbTeeHookTeam, &g_Config.m_KxTbTeeHookFriend, &g_Config.m_KxTbTeeHookDummy,
		&g_Config.m_KxTbTeeHookClanmate, &g_Config.m_KxTbTeeHookTargetsFilter, g_Config.m_KxTbTeeHookTargetsIds,
		&g_Config.m_KxTbTeeHookFreeze, &g_Config.m_KxTbTeeHookFngFreeze, &g_Config.m_KxTbTeeHookAutoSwitch, &g_Config.m_KxTbTeeHookPriority, &g_Config.m_KxTbTeeHookLatency, &g_Config.m_KxTbTeeHookLatencyMin, &g_Config.m_KxTbTeeHookUseSilentAB, &g_Config.m_KxTbTeeHookOffWhileFreeze},
};

// v1.56.294: AimBot Hook per-entity cvars — entity modes 1..5: 0 = Hookable,
// 1 = Unhookable, 2 = Freeze, 3 = Death, 4 = Others. Entity mode 0 (Tee)
// keeps s_aAbCvars[6] (the kx_ab_tee_hook_* block). A separate struct: map blocks
// have no player filters, no prediction (blocks don't move), fixed visibility
// checks and no weapon auto-switch — those settings are
// meaningless here and are not exposed at all.
struct KxAbEntCvars
{
	int *pEnabled;
	int *pFov;
	int *pRadius;
	int *pRaycastShow;
	int *pJitter;
	int *pAimMode;
	int *pSilent;
	int *pSmoothSpeed;
	int *pSmoothCenterSnap;
	int *pPriority;
	int *pOffWhileFreeze;
};

static const KxAbEntCvars s_aAbEntCvars[] = {
	{&g_Config.m_KxAbTileHookEnabled, &g_Config.m_KxAbTileHookFov, &g_Config.m_KxAbTileHookRadius,
		&g_Config.m_KxAbTileHookRaycastShow, &g_Config.m_KxAbTileHookJitter, &g_Config.m_KxAbTileHookAimMode,
		&g_Config.m_KxAbTileHookSilent, &g_Config.m_KxAbTileHookSmoothSpeed,
		&g_Config.m_KxAbTileHookSmoothCenterSnap, &g_Config.m_KxAbTileHookPriority,
		&g_Config.m_KxAbTileHookOffWhileFreeze},
	{&g_Config.m_KxAbEntUnhookableEnabled, &g_Config.m_KxAbEntUnhookableFov, &g_Config.m_KxAbEntUnhookableRadius,
		&g_Config.m_KxAbEntUnhookableRaycastShow, &g_Config.m_KxAbEntUnhookableJitter, &g_Config.m_KxAbEntUnhookableAimMode,
		&g_Config.m_KxAbEntUnhookableSilent, &g_Config.m_KxAbEntUnhookableSmoothSpeed,
		&g_Config.m_KxAbEntUnhookableSmoothCenterSnap, &g_Config.m_KxAbEntUnhookablePriority,
		&g_Config.m_KxAbEntUnhookableOffWhileFreeze},
	{&g_Config.m_KxAbEntFreezeEnabled, &g_Config.m_KxAbEntFreezeFov, &g_Config.m_KxAbEntFreezeRadius,
		&g_Config.m_KxAbEntFreezeRaycastShow, &g_Config.m_KxAbEntFreezeJitter, &g_Config.m_KxAbEntFreezeAimMode,
		&g_Config.m_KxAbEntFreezeSilent, &g_Config.m_KxAbEntFreezeSmoothSpeed,
		&g_Config.m_KxAbEntFreezeSmoothCenterSnap, &g_Config.m_KxAbEntFreezePriority,
		&g_Config.m_KxAbEntFreezeOffWhileFreeze},
	{&g_Config.m_KxAbEntDeathEnabled, &g_Config.m_KxAbEntDeathFov, &g_Config.m_KxAbEntDeathRadius,
		&g_Config.m_KxAbEntDeathRaycastShow, &g_Config.m_KxAbEntDeathJitter, &g_Config.m_KxAbEntDeathAimMode,
		&g_Config.m_KxAbEntDeathSilent, &g_Config.m_KxAbEntDeathSmoothSpeed,
		&g_Config.m_KxAbEntDeathSmoothCenterSnap, &g_Config.m_KxAbEntDeathPriority,
		&g_Config.m_KxAbEntDeathOffWhileFreeze},
	{&g_Config.m_KxAbEntOthersEnabled, &g_Config.m_KxAbEntOthersFov, &g_Config.m_KxAbEntOthersRadius,
		&g_Config.m_KxAbEntOthersRaycastShow, &g_Config.m_KxAbEntOthersJitter, &g_Config.m_KxAbEntOthersAimMode,
		&g_Config.m_KxAbEntOthersSilent, &g_Config.m_KxAbEntOthersSmoothSpeed,
		&g_Config.m_KxAbEntOthersSmoothCenterSnap, &g_Config.m_KxAbEntOthersPriority,
		&g_Config.m_KxAbEntOthersOffWhileFreeze},
};

// v1.56.294: TriggerBot Hook per-entity cvars — same entity order as above.
struct KxTbEntCvars
{
	int *pEnabled;
	int *pTriggerMode;
	int *pFov;
	int *pRadius;
	int *pRaycastShow;
	int *pPriority;
	int *pLatency;
	int *pLatencyMin;
	int *pUseSilentAB;
	int *pOffWhileFreeze;
};

static const KxTbEntCvars s_aTbEntCvars[] = {
	{&g_Config.m_KxTbTileHookEnabled, &g_Config.m_KxTbTileHookTriggerMode,
		&g_Config.m_KxTbTileHookFov, &g_Config.m_KxTbTileHookRadius,
		&g_Config.m_KxTbTileHookRaycastShow,
		&g_Config.m_KxTbTileHookPriority, &g_Config.m_KxTbTileHookLatency, &g_Config.m_KxTbTileHookLatencyMin, &g_Config.m_KxTbTileHookUseSilentAB, &g_Config.m_KxTbTileHookOffWhileFreeze},
	{&g_Config.m_KxTbEntUnhookableEnabled, &g_Config.m_KxTbEntUnhookableTriggerMode,
		&g_Config.m_KxTbEntUnhookableFov, &g_Config.m_KxTbEntUnhookableRadius,
		&g_Config.m_KxTbEntUnhookableRaycastShow,
		&g_Config.m_KxTbEntUnhookablePriority, &g_Config.m_KxTbEntUnhookableLatency, nullptr, &g_Config.m_KxTbEntUnhookableUseSilentAB, &g_Config.m_KxTbEntUnhookableOffWhileFreeze},
	{&g_Config.m_KxTbEntFreezeEnabled, &g_Config.m_KxTbEntFreezeTriggerMode,
		&g_Config.m_KxTbEntFreezeFov, &g_Config.m_KxTbEntFreezeRadius,
		&g_Config.m_KxTbEntFreezeRaycastShow,
		&g_Config.m_KxTbEntFreezePriority, &g_Config.m_KxTbEntFreezeLatency, nullptr, &g_Config.m_KxTbEntFreezeUseSilentAB, &g_Config.m_KxTbEntFreezeOffWhileFreeze},
	{&g_Config.m_KxTbEntDeathEnabled, &g_Config.m_KxTbEntDeathTriggerMode,
		&g_Config.m_KxTbEntDeathFov, &g_Config.m_KxTbEntDeathRadius,
		&g_Config.m_KxTbEntDeathRaycastShow,
		&g_Config.m_KxTbEntDeathPriority, &g_Config.m_KxTbEntDeathLatency, nullptr, &g_Config.m_KxTbEntDeathUseSilentAB, &g_Config.m_KxTbEntDeathOffWhileFreeze},
	{&g_Config.m_KxTbEntOthersEnabled, &g_Config.m_KxTbEntOthersTriggerMode,
		&g_Config.m_KxTbEntOthersFov, &g_Config.m_KxTbEntOthersRadius,
		&g_Config.m_KxTbEntOthersRaycastShow,
		&g_Config.m_KxTbEntOthersPriority, &g_Config.m_KxTbEntOthersLatency, nullptr, &g_Config.m_KxTbEntOthersUseSilentAB, &g_Config.m_KxTbEntOthersOffWhileFreeze},
};

// v1.56.294: weapon tables only — every pointer is set, so no nullptr checks.
static void KxAbPull(CAimBot::SWeaponSettings &s, const KxAbCvars &c)
{
	s.m_Enabled = *c.pEnabled != 0;
	s.m_Fov = (float)*c.pFov;
	s.m_Radius = (float)*c.pRadius;
	s.m_UseRaycastShow = *c.pRaycastShow != 0;
	s.m_UseAngle = true;
	s.m_Jitter = (float)*c.pJitter;
	s.m_AimMode = *c.pAimMode;
	s.m_Silent = *c.pSilent != 0;
	s.m_SmoothSpeed = *c.pSmoothSpeed / 10.0f;
	s.m_SmoothCenterSnap = *c.pSmoothCenterSnap != 0;
	s.m_OffWhileFreeze = *c.pOffWhileFreeze != 0;
	s.m_TeamFilter = *c.pTeam;
	s.m_FriendFilter = *c.pFriend;
	s.m_DummyFilter = *c.pDummy;
	s.m_ClanmateFilter = *c.pClanmate;
	s.m_TargetsFilter = *c.pTargetsFilter;
	str_copy(s.m_aTargetsFilter, c.pTargetsIds, sizeof(s.m_aTargetsFilter));
	s.m_FreezeFilter = *c.pFreeze;
	s.m_FngFreeze = *c.pFngFreeze != 0;
	s.m_AutoSwitchWeapon = *c.pAutoSwitch != 0;
	s.m_Priority = *c.pPriority;
}

static void KxAbPush(const CAimBot::SWeaponSettings &s, const KxAbCvars &c)
{
	*c.pEnabled = s.m_Enabled ? 1 : 0;
	*c.pFov = (int)(s.m_Fov + 0.5f);
	*c.pRadius = (int)(s.m_Radius + 0.5f);
	*c.pRaycastShow = s.m_UseRaycastShow ? 1 : 0;
	*c.pUseAngle = 1;
	*c.pJitter = (int)(s.m_Jitter + 0.5f);
	*c.pAimMode = s.m_AimMode;
	*c.pSilent = s.m_Silent ? 1 : 0;
	*c.pSmoothSpeed = (int)(s.m_SmoothSpeed * 10.0f + 0.5f);
	*c.pSmoothCenterSnap = s.m_SmoothCenterSnap ? 1 : 0;
	*c.pOffWhileFreeze = s.m_OffWhileFreeze ? 1 : 0;
	*c.pTeam = s.m_TeamFilter;
	*c.pFriend = s.m_FriendFilter;
	*c.pDummy = s.m_DummyFilter;
	*c.pClanmate = s.m_ClanmateFilter;
	*c.pTargetsFilter = s.m_TargetsFilter;
	str_copy(c.pTargetsIds, s.m_aTargetsFilter, 64);
	*c.pFreeze = s.m_FreezeFilter;
	*c.pFngFreeze = s.m_FngFreeze ? 1 : 0;
	*c.pAutoSwitch = s.m_AutoSwitchWeapon ? 1 : 0;
	*c.pPriority = s.m_Priority;
}

static void KxTbPull(CAimBot::SWeaponSettings &s, const KxTbCvars &c)
{
	s.m_Enabled = *c.pEnabled != 0;
	s.m_TriggerMode = *c.pTriggerMode;
	s.m_Fov = (float)*c.pFov;
	s.m_Radius = (float)*c.pRadius;
	s.m_UseRaycastShow = *c.pRaycastShow != 0;
	s.m_TeamFilter = *c.pTeam;
	s.m_FriendFilter = *c.pFriend;
	s.m_DummyFilter = *c.pDummy;
	s.m_ClanmateFilter = *c.pClanmate;
	s.m_TargetsFilter = *c.pTargetsFilter;
	str_copy(s.m_aTargetsFilter, c.pTargetsIds, sizeof(s.m_aTargetsFilter));
	s.m_FreezeFilter = *c.pFreeze;
	s.m_FngFreeze = *c.pFngFreeze != 0;
	s.m_AutoSwitchWeapon = *c.pAutoSwitch != 0;
	s.m_Priority = *c.pPriority;
	s.m_RandomLatencyMax = *c.pLatency;
	s.m_RandomLatencyMin = *c.pLatencyMin;
	s.m_UseSilentChannelAB = *c.pUseSilentAB != 0;
	s.m_OffWhileFreeze = *c.pOffWhileFreeze != 0;
}

static void KxTbPush(const CAimBot::SWeaponSettings &s, const KxTbCvars &c)
{
	*c.pEnabled = s.m_Enabled ? 1 : 0;
	*c.pTriggerMode = s.m_TriggerMode;
	*c.pFov = (int)(s.m_Fov + 0.5f);
	*c.pRadius = (int)(s.m_Radius + 0.5f);
	*c.pRaycastShow = s.m_UseRaycastShow ? 1 : 0;
	*c.pTeam = s.m_TeamFilter;
	*c.pFriend = s.m_FriendFilter;
	*c.pDummy = s.m_DummyFilter;
	*c.pClanmate = s.m_ClanmateFilter;
	*c.pTargetsFilter = s.m_TargetsFilter;
	str_copy(c.pTargetsIds, s.m_aTargetsFilter, 64);
	*c.pFreeze = s.m_FreezeFilter;
	*c.pFngFreeze = s.m_FngFreeze ? 1 : 0;
	*c.pAutoSwitch = s.m_AutoSwitchWeapon ? 1 : 0;
	*c.pPriority = s.m_Priority;
	*c.pLatency = s.m_RandomLatencyMax;
	*c.pLatencyMin = s.m_RandomLatencyMin;
	*c.pUseSilentAB = s.m_UseSilentChannelAB ? 1 : 0;
	*c.pOffWhileFreeze = s.m_OffWhileFreeze ? 1 : 0;
}

// v1.56.294: per-entity pull/push — only the fields that exist in the entity
// struct; everything else in SWeaponSettings keeps its default for these
// blocks (and is never used by the entity targeting path).
static void KxAbEntPull(CAimBot::SWeaponSettings &s, const KxAbEntCvars &c)
{
	s.m_Enabled = *c.pEnabled != 0;
	s.m_Fov = (float)*c.pFov;
	s.m_Radius = (float)*c.pRadius;
	s.m_UseRaycastShow = *c.pRaycastShow != 0;
	s.m_Jitter = (float)*c.pJitter;
	s.m_AimMode = *c.pAimMode;
	s.m_Silent = *c.pSilent != 0;
	s.m_SmoothSpeed = *c.pSmoothSpeed / 10.0f;
	s.m_SmoothCenterSnap = *c.pSmoothCenterSnap != 0;
	s.m_Priority = *c.pPriority;
	s.m_OffWhileFreeze = *c.pOffWhileFreeze != 0;
}

static void KxAbEntPush(const CAimBot::SWeaponSettings &s, const KxAbEntCvars &c)
{
	*c.pEnabled = s.m_Enabled ? 1 : 0;
	*c.pFov = (int)(s.m_Fov + 0.5f);
	*c.pRadius = (int)(s.m_Radius + 0.5f);
	*c.pRaycastShow = s.m_UseRaycastShow ? 1 : 0;
	*c.pJitter = (int)(s.m_Jitter + 0.5f);
	*c.pAimMode = s.m_AimMode;
	*c.pSilent = s.m_Silent ? 1 : 0;
	*c.pSmoothSpeed = (int)(s.m_SmoothSpeed * 10.0f + 0.5f);
	*c.pSmoothCenterSnap = s.m_SmoothCenterSnap ? 1 : 0;
	*c.pPriority = s.m_Priority;
	*c.pOffWhileFreeze = s.m_OffWhileFreeze ? 1 : 0;
}

static void KxTbEntPull(CAimBot::SWeaponSettings &s, const KxTbEntCvars &c)
{
	s.m_Enabled = *c.pEnabled != 0;
	s.m_TriggerMode = *c.pTriggerMode;
	s.m_Fov = (float)*c.pFov;
	s.m_Radius = (float)*c.pRadius;
	s.m_UseRaycastShow = *c.pRaycastShow != 0;
	s.m_Priority = *c.pPriority;
	s.m_RandomLatencyMax = *c.pLatency;
	if(c.pLatencyMin)
		s.m_RandomLatencyMin = *c.pLatencyMin;
	s.m_UseSilentChannelAB = *c.pUseSilentAB != 0;
	s.m_OffWhileFreeze = *c.pOffWhileFreeze != 0;
}

static void KxTbEntPush(const CAimBot::SWeaponSettings &s, const KxTbEntCvars &c)
{
	*c.pEnabled = s.m_Enabled ? 1 : 0;
	*c.pTriggerMode = s.m_TriggerMode;
	*c.pFov = (int)(s.m_Fov + 0.5f);
	*c.pRadius = (int)(s.m_Radius + 0.5f);
	*c.pRaycastShow = s.m_UseRaycastShow ? 1 : 0;
	*c.pPriority = s.m_Priority;
	*c.pLatency = s.m_RandomLatencyMax;
	if(c.pLatencyMin)
		*c.pLatencyMin = s.m_RandomLatencyMin;
	*c.pUseSilentAB = s.m_UseSilentChannelAB ? 1 : 0;
	*c.pOffWhileFreeze = s.m_OffWhileFreeze ? 1 : 0;
}

// v1.56.292: settings block of Hook entity mode Entity (0 -> the Hook weapon
// block). Entity is clamped to 0..5; block entities live in the *HookEnt
// arrays at index Entity - 1.
CAimBot::SWeaponSettings &CAimBot::AimBotHookSettings(int Entity)
{
	if(Entity < 1)
		return m_AimBotWeapons[6];
	if(Entity > NUM_HOOK_ENTITIES)
		Entity = NUM_HOOK_ENTITIES;
	return m_AimBotHookEnt[Entity - 1];
}

const CAimBot::SWeaponSettings &CAimBot::AimBotHookSettings(int Entity) const
{
	if(Entity < 1)
		return m_AimBotWeapons[6];
	if(Entity > NUM_HOOK_ENTITIES)
		Entity = NUM_HOOK_ENTITIES;
	return m_AimBotHookEnt[Entity - 1];
}

CAimBot::SWeaponSettings &CAimBot::TriggerBotHookSettings(int Entity)
{
	if(Entity < 1)
		return m_TriggerBotWeapons[6];
	if(Entity > NUM_HOOK_ENTITIES)
		Entity = NUM_HOOK_ENTITIES;
	return m_TriggerBotHookEnt[Entity - 1];
}

const CAimBot::SWeaponSettings &CAimBot::TriggerBotHookSettings(int Entity) const
{
	if(Entity < 1)
		return m_TriggerBotWeapons[6];
	if(Entity > NUM_HOOK_ENTITIES)
		Entity = NUM_HOOK_ENTITIES;
	return m_TriggerBotHookEnt[Entity - 1];
}

// v1.56.255: per-weapon settings persistence. Pulls the saved cvars into the
// weapon structs once at startup (settings.cfg is loaded before the first
// tick), then pushes the structs back to g_Config every tick afterwards, so
// ClickGUI edits are saved to settings.cfg like any other cvar.
void CAimBot::SyncSavedSettings()
{
	static bool s_Init = false;
	if(!s_Init)
	{
		s_Init = true;
		for(int w = 0; w < NUM_WEAPONS_AIM; w++)
			KxAbPull(m_AimBotWeapons[w], s_aAbCvars[w]);
		// v1.56.292: per-entity Hook blocks (entity modes 1..5).
		for(int e = 0; e < NUM_HOOK_ENTITIES; e++)
			KxAbEntPull(m_AimBotHookEnt[e], s_aAbEntCvars[e]);
		for(int w = 0; w < NUM_WEAPONS_TRIGGER; w++)
			KxTbPull(m_TriggerBotWeapons[w], s_aTbCvars[w]);
		for(int e = 0; e < NUM_HOOK_ENTITIES; e++)
			KxTbEntPull(m_TriggerBotHookEnt[e], s_aTbEntCvars[e]);
		m_AimBotShowFov = g_Config.m_KxAimBotShowFov != 0;
		m_AimBotShowRadius = g_Config.m_KxAimBotShowRadius != 0;
		m_AimBotUseRaycastShow = g_Config.m_KxAimBotRaycastShow != 0;
		m_TriggerBotShowFov = g_Config.m_KxTriggerBotShowFov != 0;
		m_TriggerBotShowRadius = g_Config.m_KxTriggerBotShowRadius != 0;
		m_TriggerBotUseRaycastShow = g_Config.m_KxTriggerBotRaycastShow != 0;
		return;
	}
	for(int w = 0; w < NUM_WEAPONS_AIM; w++)
		KxAbPush(m_AimBotWeapons[w], s_aAbCvars[w]);
	// v1.56.292: per-entity Hook blocks (entity modes 1..5).
	for(int e = 0; e < NUM_HOOK_ENTITIES; e++)
		KxAbEntPush(m_AimBotHookEnt[e], s_aAbEntCvars[e]);
	for(int w = 0; w < NUM_WEAPONS_TRIGGER; w++)
		KxTbPush(m_TriggerBotWeapons[w], s_aTbCvars[w]);
	for(int e = 0; e < NUM_HOOK_ENTITIES; e++)
		KxTbEntPush(m_TriggerBotHookEnt[e], s_aTbEntCvars[e]);
	g_Config.m_KxAimBotShowFov = m_AimBotShowFov ? 1 : 0;
	g_Config.m_KxAimBotShowRadius = m_AimBotShowRadius ? 1 : 0;
	g_Config.m_KxAimBotRaycastShow = m_AimBotUseRaycastShow ? 1 : 0;
	g_Config.m_KxTriggerBotShowFov = m_TriggerBotShowFov ? 1 : 0;
	g_Config.m_KxTriggerBotShowRadius = m_TriggerBotShowRadius ? 1 : 0;
	g_Config.m_KxTriggerBotRaycastShow = m_TriggerBotUseRaycastShow ? 1 : 0;
}

void CAimBot::OnReset()
{
        // v1.56.292: drop pending TriggerBot trigger state (all channels).
        for(auto &FireState : m_aTriggerBotFireStates)
                FireState = STriggerChannelState();
        for(auto &HookState : m_TriggerBotHookStates)
                HookState = STriggerChannelState();
        m_TriggerBotLastTick = -1;
        std::fill(std::begin(m_aManualHookReleases), std::end(m_aManualHookReleases), 0u);
        m_PrevFire = false;
        m_PrevHook = false;
        for(auto &State : m_aHookJitter)
                State = SHookJitterState{};
        // v1.56.262: drop pending Edge snap restore + Smooth silent glide state.
        m_AimEdgeRestore = false;
        m_SilentSmoothInit = false;
	ResetPredictionCaches();
}

void CAimBot::ResetPredictionCaches()
{
	m_LivePrediction.m_Valid = false;
	m_PlaygroundPrediction.m_Valid = false;
	if(++m_LineTraceCacheEpoch == 0)
	{
		for(auto &Entry : m_aLineTraceCache)
			Entry.m_Epoch = 0;
		m_LineTraceCacheEpoch = 1;
	}
	std::fill(std::begin(m_aLineTraceReplacement), std::end(m_aLineTraceReplacement), 0);
}

bool CAimBot::TraceHookCached(const CCollision *pCollision, const vec2 &From, const vec2 &To, vec2 *pHitPos, int *pHitTile)
{
	if(!pCollision)
		return KxTraceHook(pCollision, From, To, pHitPos, pHitTile);

	std::uint32_t Hash = (std::uint32_t)std::hash<const CCollision *>{}(pCollision);
	const auto MixHash = [&Hash](std::uint32_t Value) {
		Hash ^= Value + 0x9e3779b9U + (Hash << 6) + (Hash >> 2);
	};
	MixHash((std::uint32_t)std::hash<float>{}(From.x));
	MixHash((std::uint32_t)std::hash<float>{}(From.y));
	MixHash((std::uint32_t)std::hash<float>{}(To.x));
	MixHash((std::uint32_t)std::hash<float>{}(To.y));
	const int Set = Hash & (LINE_TRACE_CACHE_SETS - 1);
	const int FirstEntry = Set * LINE_TRACE_CACHE_WAYS;
	int EmptyEntry = -1;
	for(int Way = 0; Way < LINE_TRACE_CACHE_WAYS; ++Way)
	{
		SLineTraceCacheEntry &Entry = m_aLineTraceCache[FirstEntry + Way];
		if(Entry.m_Epoch != m_LineTraceCacheEpoch)
		{
			if(EmptyEntry < 0)
				EmptyEntry = FirstEntry + Way;
			continue;
		}
		if(Entry.m_pCollision == pCollision && Entry.m_From.x == From.x && Entry.m_From.y == From.y &&
			Entry.m_To.x == To.x && Entry.m_To.y == To.y)
		{
			if(pHitPos)
				*pHitPos = Entry.m_HitPos;
			if(pHitTile)
				*pHitTile = Entry.m_HitTile;
			return Entry.m_Hit;
		}
	}

	const int EntryIndex = EmptyEntry >= 0 ? EmptyEntry :
		FirstEntry + (m_aLineTraceReplacement[Set]++ % LINE_TRACE_CACHE_WAYS);
	SLineTraceCacheEntry &Entry = m_aLineTraceCache[EntryIndex];
	vec2 HitPos = To;
	int HitTile = 0;
	const bool Hit = KxTraceHook(pCollision, From, To, &HitPos, &HitTile);
	Entry.m_pCollision = pCollision;
	Entry.m_From = From;
	Entry.m_To = To;
	Entry.m_HitPos = HitPos;
	Entry.m_HitTile = HitTile;
	Entry.m_Hit = Hit;
	Entry.m_Epoch = m_LineTraceCacheEpoch;
	if(pHitPos)
		*pHitPos = HitPos;
	if(pHitTile)
		*pHitTile = HitTile;
	return Hit;
}

bool CAimBot::PreparePrediction(CGameWorld &World, int LocalId, SPredictionCache &Cache, bool Isolated)
{
	const int Tick = World.GameTick();
	if(Cache.m_Valid && Cache.m_pSource == &World && Cache.m_Tick == Tick && Cache.m_LocalId == LocalId)
		return true;

	Cache.m_Valid = false;
	Cache.m_pSource = &World;
	Cache.m_Tick = Tick;
	Cache.m_LocalId = LocalId;
	std::fill(std::begin(Cache.m_aValid), std::end(Cache.m_aValid), false);

	CGameWorld PredWorld;
	if(Isolated)
		PredWorld.CopyWorldIsolated(&World);
	else
		PredWorld.CopyWorld(&World);

	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		if(CCharacter *pCharacter = PredWorld.GetCharacterById(ClientId))
		{
			Cache.m_aPositions[ClientId][0] = pCharacter->Core()->m_Pos;
			Cache.m_aValid[ClientId] = true;
		}
	}

	const int StartTick = PredWorld.GameTick();
	for(int PredictionTick = 1; PredictionTick <= MAX_PREDICT_TICKS; ++PredictionTick)
	{
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
		{
			CCharacter *pCharacter = PredWorld.GetCharacterById(ClientId);
			if(!pCharacter)
				continue;
			CNetObj_PlayerInput Input = pCharacter->Core()->m_Input;
			pCharacter->OnDirectInput(&Input);
		}
		PredWorld.m_GameTick = StartTick + PredictionTick;
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
		{
			CCharacter *pCharacter = PredWorld.GetCharacterById(ClientId);
			if(!pCharacter)
				continue;
			CNetObj_PlayerInput Input = pCharacter->Core()->m_Input;
			pCharacter->OnPredictedInput(&Input);
		}
		PredWorld.Tick();
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
		{
			if(CCharacter *pCharacter = PredWorld.GetCharacterById(ClientId))
				Cache.m_aPositions[ClientId][PredictionTick] = pCharacter->Core()->m_Pos;
			else
				Cache.m_aValid[ClientId] = false;
		}
	}

	Cache.m_Valid = true;
	return true;
}

float CAimBot::GetWeaponRadius(int Weapon) const
{
        CGameClient *pGame = GameClient();
        const CTuningParams *pT = pGame->m_PredictedWorld.GlobalTuning();
        if(!pT)
                return 300.0f;
        switch(Weapon)
        {
        case WEAPON_HAMMER: return 28.0f * 2.0f;
        case WEAPON_GUN: return pT->m_GunSpeed * pT->m_GunLifetime;
        case WEAPON_SHOTGUN: return pT->m_LaserReach; // NOT ShotgunSpeed*Lifetime
        case WEAPON_GRENADE: return pT->m_GrenadeSpeed * pT->m_GrenadeLifetime;
        case WEAPON_LASER: return pT->m_LaserReach;
        case WEAPON_NINJA: return 280.0f;
        case 6: return pT->m_HookLength; // hook
        default: return 300.0f;
        }
}

void CAimBot::OnUpdate()
{
	// AimBot/TriggerBot logic runs in OnUpdate (BEFORE SnapInput) so silent aim
	// via m_SilentAimActive is applied to m_TargetX/Y in SnapInput.
	// v1.56.255: per-weapon settings persistence (pull once / push every tick).
	SyncSavedSettings();
	ResetPredictionCaches();
	const bool TasOwned = GameClient()->m_Tas.IsJoined() || GameClient()->m_Tas.IsRealPlaying();
	// Release anything the live TriggerBot still holds when the bot is turned
	// off or TAS takes over; otherwise the held m_Fire/m_Hook bit would stay
	// in the input buffer until the user pressed the key.
	if(TasOwned || !g_Config.m_KxTriggerBot)
		ReleaseLiveTriggerBot();
	if(TasOwned)
		return;
	if(g_Config.m_KxAimBot)
                UpdateAimBot();
        if(g_Config.m_KxTriggerBot)
                UpdateTriggerBot();
}

void CAimBot::OnRender()
{
        // Render FOV/Radius circles for current weapon (visual only, no logic).
        // Use m_aClients[LocalId].m_RenderPos — the SAME interpolated render position
        // CPlayers::OnRender uses to draw the tee (see players.cpp:299). This keeps the
        // circles glued to the visible tee during movement (no jerk from prediction lag).
        CGameClient *pGame = GameClient();
        int LocalId = pGame->m_Snap.m_LocalClientId;
        if(LocalId < 0 || !pGame->m_Snap.m_aCharacters[LocalId].m_Active)
                return;

        // Perf: nothing to draw when both visual helpers are disabled. Skip the
        // projection setup and weapon lookup below in that case.
        if(!g_Config.m_KxAimBot && !g_Config.m_KxTriggerBot)
                return;

        vec2 MyPos = pGame->m_aClients[LocalId].m_RenderPos;
        vec2 LocalAim = pGame->m_Controls.m_aMousePos[g_Config.m_ClDummy];
        vec2 AimDir = normalize(LocalAim);
        if(length(AimDir) < 0.001f)
                AimDir = vec2(1, 0);

        // Active weapon from predicted world (snapshot doesn't expose it directly).
        CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(LocalId);
        int weapon = pChar ? pChar->GetActiveWeapon() : -1;
        // Off while freeze (per weapon) — a paused weapon doesn't render its
        // FOV/Radius either.
        const bool WeFrozen = pChar && ((pChar->m_FreezeTime > 0) || pChar->Core()->m_DeepFrozen);
        const bool WeNinja = weapon == WEAPON_NINJA;
        Graphics()->MapScreenToInterface(pGame->m_Camera.m_Center.x, pGame->m_Camera.m_Center.y, pGame->m_Camera.m_Zoom);

        float alpha = KxLineAlpha(KX_LINE_AIMBOT); // v1.56.108: per-component

        if(g_Config.m_KxAimBot)
        {
                // Active weapon (0-5)
                if(weapon >= 0 && weapon < NUM_WEAPONS_AIM - 1 && m_AimBotWeapons[weapon].m_Enabled &&
                        !(m_AimBotWeapons[weapon].m_OffWhileFreeze && (WeFrozen || (m_AimBotWeapons[weapon].m_FngFreeze && WeNinja))))
                {
                        if(m_AimBotShowFov)
                        RenderFov(m_AimBotWeapons[weapon], MyPos, AimDir, alpha, weapon);
                        if(m_AimBotShowRadius)
                        RenderRadius(m_AimBotWeapons[weapon], MyPos, AimDir, alpha, weapon);
                }
                // Hook (6) — v1.56.248: show FOV/radius ALWAYS when the hook weapon is
                // enabled (previously gated on hook held / AimMode=always).
                // v1.56.294: EVERY enabled hook block draws its own zone —
                // channel 0 (Tee, players) plus the per-entity blocks 1..5. The
                // Entity Mode dropdown only picks the block being edited.
                for(int EntityMode = 0; EntityMode <= NUM_HOOK_ENTITIES; EntityMode++)
                {
                        const SWeaponSettings &HookShow = AimBotHookSettings(EntityMode);
                        if(!HookShow.m_Enabled)
                                continue;
                        if(HookShow.m_OffWhileFreeze && (WeFrozen || (HookShow.m_FngFreeze && WeNinja)))
                                continue;
                        if(m_AimBotShowFov)
                                RenderFov(HookShow, MyPos, AimDir, alpha, 6, EntityMode);
                        if(m_AimBotShowRadius)
                                RenderRadius(HookShow, MyPos, AimDir, alpha, 6, EntityMode);
                }
        }
        if(g_Config.m_KxTriggerBot)
        {
                if(weapon >= 0 && weapon < NUM_WEAPONS_TRIGGER - 1 && m_TriggerBotWeapons[weapon].m_Enabled &&
                        !(m_TriggerBotWeapons[weapon].m_OffWhileFreeze && (WeFrozen || (m_TriggerBotWeapons[weapon].m_FngFreeze && WeNinja))))
                {
                        vec2 TbAimDir = AimDir;
                        // v1.56.279: Use silent channel AB — while the silent aim is in
                        // action, draw the zone along the SILENT direction.
                        if(m_TriggerBotWeapons[weapon].m_UseSilentChannelAB && pGame->m_Controls.m_SilentAimActive)
                        {
                                const vec2 SilentAim = pGame->m_Controls.m_SilentAimOffset;
                                if(length(SilentAim) > 0.001f)
                                        TbAimDir = normalize(SilentAim);
                        }
                        if(m_TriggerBotShowFov)
                                RenderFov(m_TriggerBotWeapons[weapon], MyPos, TbAimDir, alpha * 0.7f, weapon);
                        if(m_TriggerBotShowRadius)
                                RenderRadius(m_TriggerBotWeapons[weapon], MyPos, TbAimDir, alpha * 0.7f, weapon);
                }
                // v1.56.292: Hook trigger (index 6) — its own channel(s), shown
                // regardless of the held weapon. v1.56.294: EVERY enabled hook
                // block draws its own zone (Tee + per-entity blocks).
                for(int EntityMode = 0; EntityMode <= NUM_HOOK_ENTITIES; EntityMode++)
                {
                        const SWeaponSettings &TbHookShow = TriggerBotHookSettings(EntityMode);
                        if(!TbHookShow.m_Enabled)
                                continue;
                        if(TbHookShow.m_OffWhileFreeze && (WeFrozen || (TbHookShow.m_FngFreeze && WeNinja)))
                                continue;
                        vec2 TbAimDir = AimDir;
                        if(TbHookShow.m_UseSilentChannelAB && pGame->m_Controls.m_SilentAimActive)
                        {
                                const vec2 SilentAim = pGame->m_Controls.m_SilentAimOffset;
                                if(length(SilentAim) > 0.001f)
                                        TbAimDir = normalize(SilentAim);
                        }
                        if(m_TriggerBotShowFov)
                                RenderFov(TbHookShow, MyPos, TbAimDir, alpha * 0.7f, 6, EntityMode);
                        if(m_TriggerBotShowRadius)
                                RenderRadius(TbHookShow, MyPos, TbAimDir, alpha * 0.7f, 6, EntityMode);
                }
        }

}

bool CAimBot::PassesFilters(int ClientId, int LocalId, const SWeaponSettings &Settings)
{
        CGameClient *pGame = GameClient();
        if(!pGame->m_aClients[ClientId].m_Active)
                return false;
        if(!pGame->m_Snap.m_aCharacters[ClientId].m_Active)
                return false;
        // Team filter: 0=both 1=my 2=war 3=blue 4=red (v1.56.275).
        // "Team" = REAL team (red/blue); My/War compare real team with ours.
        const int MyRealTeam = pGame->m_aClients[LocalId].m_Team;
        if(Settings.m_TeamFilter == 1)
        {
                if(pGame->m_aClients[ClientId].m_Team != MyRealTeam)
                        return false;
        }
        else if(Settings.m_TeamFilter == 2)
        {
                if(pGame->m_aClients[ClientId].m_Team == MyRealTeam)
                        return false;
        }
        else if(Settings.m_TeamFilter == 3)
        {
                if(pGame->m_aClients[ClientId].m_Team != TEAM_BLUE)
                        return false;
        }
        else if(Settings.m_TeamFilter == 4)
        {
                if(pGame->m_aClients[ClientId].m_Team != TEAM_RED)
                        return false;
        }
        // Friend filter
        if(Settings.m_FriendFilter == 1 && pGame->m_aClients[ClientId].m_Friend)
                return false;
        if(Settings.m_FriendFilter == 2 && !pGame->m_aClients[ClientId].m_Friend)
                return false;
        // Dummy filter
        bool isDummy = false;
        for(int d = 0; d < MAX_DUMMIES; d++)
        {
                if(pGame->m_aLocalIds[d] == ClientId)
                {
                        isDummy = true;
                        break;
                }
        }
        if(Settings.m_DummyFilter == 1 && isDummy)
                return false;
        if(Settings.m_DummyFilter == 2 && !isDummy)
                return false;
        bool isClanmate = str_comp(pGame->m_aClients[ClientId].m_aClan, pGame->m_aClients[LocalId].m_aClan) == 0;
        if(Settings.m_ClanmateFilter == 1 && isClanmate)
                return false;
        if(Settings.m_ClanmateFilter == 2 && !isClanmate)
                return false;
        if(Settings.m_TargetsFilter != 0)
        {
                bool found = false;
                bool anyValid = false;
                const char *pIds = Settings.m_aTargetsFilter;
                while(*pIds)
                {
                        while(*pIds && (*pIds == ' ' || *pIds == ',' || *pIds == ';'))
                                pIds++;
                        if(!*pIds)
                                break;
                        if(*pIds >= '0' && *pIds <= '9')
                        {
                                const int id = atoi(pIds);
                                if(id >= 0 && id < 128 && pGame->m_aClients[id].m_Active)
                                {
                                        anyValid = true;
                                        if(id == ClientId)
                                                found = true;
                                }
                        }
                        while(*pIds && *pIds != ' ' && *pIds != ',' && *pIds != ';')
                                pIds++;
                }
                if(Settings.m_TargetsFilter == 1 && anyValid && !found)
                        return false;
                if(Settings.m_TargetsFilter == 2 && anyValid && found)
                        return false;
        }
        // Freeze filter (LiveFrozen covers servers like FNG that hide the
        // unfreeze tick — same check as the freeze flakes rendering)
        bool isFrozen = pGame->m_aClients[ClientId].m_FreezeEnd != 0 ||
                pGame->m_aClients[ClientId].m_LiveFrozen;
        // v1.56.275: FNG Freeze — ninja counts as frozen (FNG does not sync freeze).
        if(Settings.m_FngFreeze && pGame->m_Snap.m_aCharacters[ClientId].m_Cur.m_Weapon == WEAPON_NINJA)
                isFrozen = true;
        if(Settings.m_FreezeFilter == 1 && !isFrozen)
                return false;
        if(Settings.m_FreezeFilter == 2 && isFrozen)
                return false;
        return true;
}

// v1.56.292: raw game-layer tile -> Entity Mode (same categories as Custom
// colors -> Entities): 0 = air, 1 = Hookable (TILE_SOLID), 2 = Unhookable
// (TILE_NOHOOK), 3 = Freeze (TILE_FREEZE / TILE_LFREEZE), 4 = Death
// (TILE_DEATH), 5 = Others (any other non-air game tile). Shared by the entity
// targeting, the hook-aim guard and the show-raycast.
static int KxEntityModeFromTile(int Tile)
{
        if(Tile == 0)
                return 0;
        if(Tile == TILE_SOLID)
                return 1;
        if(Tile == TILE_NOHOOK)
                return 2;
        if(Tile == TILE_FREEZE || Tile == TILE_LFREEZE)
                return 3;
        if(Tile == TILE_DEATH)
                return 4;
        return 5;
}

// CProjectile::Tick ignores tee hits in the global solo prediction mode. The
// shotgun exception is exact: on DDRace it is a laser, so it still uses the
// per-character collision rules instead of the projectile solo rule.
static bool KxSoloDisablesProjectileHit(const CGameWorld &World, int Weapon)
{
	if(!World.m_WorldConfig.m_IsSolo)
		return false;
	return Weapon == WEAPON_GUN || Weapon == WEAPON_GRENADE ||
		(Weapon == WEAPON_SHOTGUN && !World.m_WorldConfig.m_IsDDRace);
}

static bool KxRayShowBlocksByCharacter(const CGameWorld &World, int Weapon, bool CanCollide)
{
	return !KxSoloDisablesProjectileHit(World, Weapon) && CanCollide;
}

// v1.56.291: block ("entity") targeting. When EntityMode != 0 the Hook bot
// aims at a map tile of the selected category instead of a player. EntityMode
// is passed in explicitly (0 = players, 1..5 = entity, see KxEntityModeFromTile)
// so AimBot and TriggerBot can each use their own per-entity selection.
// Line of sight uses IntersectLineTeleHook: for a solid tile the first hook
// blocker must BE the target tile; for a non-solid tile the ray must reach the
// tile unobstructed. v1.56.294: the returned outAimPoint is ALWAYS the point
// where the hook ray meets the tile (the raycast angle; ~2 px inside), with
// optional Jitter applied. Returns 0 on success, -1 otherwise.
// Sets m_FoundEntityTarget.
int CAimBot::FindEntityTarget(const SWeaponSettings &Settings, const vec2 &MyPos, const vec2 &AimDir, const vec2 &AimPos, vec2 &outAimPoint, int EntityMode, const CCollision *pCollision)
{
        m_FoundEntityTarget = false;
        const CCollision *pCol = pCollision ? pCollision : GameClient()->Collision();
        if(!pCol)
                return -1;
        if(EntityMode < 1 || EntityMode > 5)
                return -1;

        const float myAngle = atan2f(AimDir.y, AimDir.x);
        const float halfFovRad = (Settings.m_Fov * 0.5f) * (pi / 180.0f);
        const float radius = Settings.m_Radius;
        const int w = pCol->GetWidth();
        const int h = pCol->GetHeight();
        int tx0 = (int)floorf((MyPos.x - radius) / 32.0f);
        int tx1 = (int)floorf((MyPos.x + radius) / 32.0f);
        int ty0 = (int)floorf((MyPos.y - radius) / 32.0f);
        int ty1 = (int)floorf((MyPos.y + radius) / 32.0f);
        if(tx0 < 0)
                tx0 = 0;
        if(ty0 < 0)
                ty0 = 0;
        if(tx1 > w - 1)
                tx1 = w - 1;
        if(ty1 > h - 1)
                ty1 = h - 1;

        // v1.56.293: Priority 0 compares (angle, distance) lexicographically, so
        // a wall the aim ray runs along selects the nearest crossed tile instead
        // of the arbitrary tile-scan order.
        float bestAngle = 1e18f;
        float bestDist = 1e18f;
        vec2 bestAim = vec2(0, 0);
        int bestTx = 0;
        int bestTy = 0;
        bool found = false;

        for(int ty = ty0; ty <= ty1; ++ty)
        {
                for(int tx = tx0; tx <= tx1; ++tx)
                {
                        // v1.56.292: RAW game-layer tile in TILE coords. GetTile() takes
                        // PIXEL coords (divides by 32 inside) and filters to
                        // TILE_SOLID..TILE_NOLASER — the old call read the tile at
                        // (tx/32, ty/32) near the map origin (almost always air) and
                        // Freeze/Others could never match. GetIndex() is the raw accessor
                        // with the same tile set as Custom colors -> Entities.
                        const int idx = pCol->GetIndex(tx, ty);
                        if(idx == 0)
                                continue;
                        if(KxEntityModeFromTile(idx) != EntityMode)
                                continue;

                        const vec2 center = vec2(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f);
                        const vec2 boxMin((float)tx * 32.0f, (float)ty * 32.0f);
                        const vec2 boxMax = boxMin + vec2(32.0f, 32.0f);
                        // v1.56.293: measure against the tile SURFACE, not its centre —
                        // the centre sits 16 px inside the block, so centre-based
                        // metrics picked tiles far away along a wall and made
                        // Priority look broken.
                        const vec2 pMe = vec2(std::clamp(MyPos.x, boxMin.x, boxMax.x), std::clamp(MyPos.y, boxMin.y, boxMax.y));
                        const float dist = length(MyPos - pMe);
                        if(dist > radius || dist < 1.0f)
                                continue;
                        // Closest point of the tile to the aim ray (project the centre
                        // onto the ray, clamp into the tile) — its "crosshair" point.
                        const vec2 proj = MyPos + AimDir * dot(center - MyPos, AimDir);
                        const vec2 pRay = vec2(std::clamp(proj.x, boxMin.x, boxMax.x), std::clamp(proj.y, boxMin.y, boxMax.y));
                        const vec2 toRay = pRay - MyPos;
                        const float angleDiff = (length_squared(toRay) > 0.0001f)
                                ? fabsf(atan2f(sinf(myAngle - atan2f(toRay.y, toRay.x)), cosf(myAngle - atan2f(toRay.y, toRay.x))))
                                : 0.0f;
                        if(angleDiff > halfFovRad)
                                continue;

                        // Line of sight — the hook ray must reach THIS tile first.
                        bool visible;
                        vec2 hitPos;
                        const bool hit = TraceHookCached(pCol, MyPos, center, &hitPos);
                        if(hit == 0)
                                visible = true; // non-solid tile: ray reaches it unobstructed
                        else
                        {
                                // v1.56.292: the hit sample's tile must use the ENGINE'S
                                // rounding (round_to_int(pos)/32 — same as GetTile /
                                // GetPureMapIndex). floor() put the ~1px-before-the-face
                                // sample into the neighbour tile and rejected valid tiles.
                                const int hx = round_to_int(hitPos.x) / 32;
                                const int hy = round_to_int(hitPos.y) / 32;
                                visible = (hx == tx && hy == ty);
                        }
                        if(!visible)
                                continue;

                        // v1.56.297: distance accounting — the hook can attach to a
                        // tile only on its last FULL step (the engine flips it to
                        // HOOK_RETRACT_START on the clamped tip before the tile
                        // check — see HOOK_TILE_REACH, ≈362 at default tuning). A tile
                        // whose hook entry lies past that can never be grabbed: the
                        // hook stops ~20 units short even though the tile surface is
                        // inside the radius slider. Never target such a tile.
                        if(hit != 0 && length(hitPos - MyPos) > HOOK_TILE_REACH)
                                continue;

                        // v1.56.294: always aim at the point where the hook ray
                        // meets the tile ("raycast angle") instead of the tile
                        // centre — hitPos for solid/blocker tiles, the first ray
                        // sample inside the tile for pass-through tiles — then
                        // nudge the point ~2 px deeper along the ray: the raycast
                        // sample sits right on the surface and the integer aim
                        // target (m_TargetX/Y) would otherwise pull the hook back
                        // off the block by ~1 px.
                        vec2 aimPoint;
                        if(hit != 0)
                                aimPoint = hitPos;
                        else
                        {
						aimPoint = center;
				const int StartTileX = round_to_int(MyPos.x) / 32;
				const int StartTileY = round_to_int(MyPos.y) / 32;
				if(StartTileX == tx && StartTileY == ty)
				{
					// Preserve the old first nonzero sample when starting inside the
					// target tile; the tile-span walker would otherwise see only i=0.
					const vec2 Direction = normalize(center - MyPos);
					aimPoint = MyPos + Direction;
				}
				else
				{
					KxWalkLineTiles(pCol, MyPos, center, [&](const vec2 &Pos, int X, int Y) {
						if(X / 32 != tx || Y / 32 != ty)
							return false;
						aimPoint = Pos;
						return true;
					});
				}
                        }
                        {
                                const vec2 toAim = aimPoint - MyPos;
                                const float aimLen = length(toAim);
                                if(aimLen > 0.001f)
                                        aimPoint += toAim / aimLen * 2.0f;
                        }

                        // v1.56.293: Priority — 0 = nearest to the crosshair (angle
                        // to the tile's closest-to-ray point; ties by distance),
                        // 1 = nearest to the aim (cursor), 2 = nearest to me.
                        // All distances use the tile surface, not the centre.
		const vec2 AimWorld = MyPos + AimPos;
		const vec2 pAim = vec2(std::clamp(AimWorld.x, boxMin.x, boxMax.x), std::clamp(AimWorld.y, boxMin.y, boxMax.y));
		const float scoreDist = (Settings.m_Priority == 1) ? length(AimWorld - pAim) : dist;
                        bool better;
                        if(!found)
                                better = true;
                        else if(Settings.m_Priority == 0)
                                better = (angleDiff < bestAngle - 1e-4f) ||
                                        (fabsf(angleDiff - bestAngle) <= 1e-4f && scoreDist < bestDist);
                        else
                                better = (scoreDist < bestDist);
                        if(better)
                        {
                                bestAngle = angleDiff;
                                bestDist = scoreDist;
                                bestAim = aimPoint;
                                bestTx = tx;
                                bestTy = ty;
                                found = true;
                        }
                }
        }

        if(!found)
                return -1;
        // v1.56.294: Jitter — randomize the aim point inside the chosen tile
        // (Jitter % of the tile half-size, max ~14 px so it stays inside),
        // retried until the hook ray still reaches that very tile.
        if(Settings.m_Jitter > 0.0f)
        {
                const float boxMinX = (float)bestTx * 32.0f;
                const float boxMinY = (float)bestTy * 32.0f;
                const float JitMax = 14.0f * (Settings.m_Jitter / 100.0f);
                for(int tryIdx = 0; tryIdx < 8; tryIdx++)
                {
                        const vec2 cand(
                                std::clamp(bestAim.x + ((float)rand() / (float)RAND_MAX * 2.0f - 1.0f) * JitMax, boxMinX + 2.0f, boxMinX + 30.0f),
                                std::clamp(bestAim.y + ((float)rand() / (float)RAND_MAX * 2.0f - 1.0f) * JitMax, boxMinY + 2.0f, boxMinY + 30.0f));
                        vec2 jitHitPos;
                        const bool jitHit = TraceHookCached(pCol, MyPos, cand, &jitHitPos, nullptr);
                        // v1.56.297: the jittered direction must still let the last
                        // full hook step reach the tile (see HOOK_TILE_REACH).
                        if(jitHit == 0 || (round_to_int(jitHitPos.x) / 32 == bestTx && round_to_int(jitHitPos.y) / 32 == bestTy &&
                                length(jitHitPos - MyPos) <= HOOK_TILE_REACH))
                        {
                                bestAim = cand;
                                break;
                        }
                }
        }
        m_FoundEntityTarget = true;
        outAimPoint = bestAim;
        return 0;
}

int CAimBot::FindTarget(const SWeaponSettings &Settings, int Weapon, int LocalId, const vec2 &MyPos, const vec2 &AimDir, const vec2 &AimPos, vec2 &outAimPoint, int EntityMode, bool AnyOnly, SHookJitterState *pHookJitter)
{
        CGameClient *pGame = GameClient();
        CCharacter *pLocalChar = pGame->m_PredictedWorld.GetCharacterById(LocalId);
        // v1.56.291: Entity Mode — the Hook bot targets map entities (blocks)
        // instead of players. Handled before the player loop (and before the
        // prediction world is allocated) so no world is created for blocks.
        m_FoundEntityTarget = false;
        if(EntityMode != 0)
                return FindEntityTarget(Settings, MyPos, AimDir, AimPos, outAimPoint, EntityMode);
        float myAngle = atan2f(AimDir.y, AimDir.x);
        float halfFovRad = (Settings.m_Fov * 0.5f) * (pi / 180.0f);
        // v1.56.263: keep the sampling/jitter circle strictly INSIDE the real
        // hitbox. Projectiles/lasers hit only when their path passes strictly
        // less than the target's ProximityRadius (= CCharacterCore::PhysicalSize()
        // = 28) from its center, so the old "+2" offset put edge samples and
        // jitter aims ~1 unit OUTSIDE the hitbox and they missed (most visible
        // with lasers). hbR below then lands 1 unit inside the edge, safe
        // against the strict '<' check and float rounding — for ALL weapons.
        constexpr float HB_HITBOX = CCharacterCore::PhysicalSize();

        int bestTarget = -1;
        float bestScore = 1e18f;
        float bestScoreDistanceSq = 1e18f;
        vec2 bestAimPoint = vec2(0, 0);
        vec2 BlockerPositions[MAX_CLIENTS];
        bool BlockerValid[MAX_CLIENTS] = {};
        bool BlockerCollides[MAX_CLIENTS] = {};
        const float intra = pGame->Client()->IntraGameTick(g_Config.m_ClDummy);
        for(int i = 0; i < MAX_CLIENTS; ++i)
        {
                if(i == LocalId || !pGame->m_aClients[i].m_Active || !pGame->m_Snap.m_aCharacters[i].m_Active)
                        continue;
                CCharacter *pBlocker = pGame->m_PredictedWorld.GetCharacterById(i);
                if(!pBlocker || !pLocalChar)
                        continue;
                const auto &Char = pGame->m_Snap.m_aCharacters[i];
                BlockerPositions[i] = mix(vec2((float)Char.m_Prev.m_X, (float)Char.m_Prev.m_Y),
                        vec2((float)Char.m_Cur.m_X, (float)Char.m_Cur.m_Y), intra);
                BlockerValid[i] = true;
                BlockerCollides[i] = !KxSoloDisablesProjectileHit(pGame->m_PredictedWorld, Weapon) &&
                        pBlocker->CanCollide(LocalId);
        }
        const auto BlockedByCharacter = [&](int TargetId, const vec2 &From, const vec2 &To) {
                const float BlockRSq = CCharacterCore::PhysicalSize() * CCharacterCore::PhysicalSize();
                const vec2 Dir = To - From;
                const float LenSq = length_squared(Dir);
                for(int i = 0; i < MAX_CLIENTS; ++i)
                {
                        if(i == TargetId || !BlockerValid[i] || !BlockerCollides[i])
                                continue;
                        float t = 0.0f;
                        if(LenSq > 0.0001f)
                                t = std::clamp(dot(BlockerPositions[i] - From, Dir) / LenSq, 0.0f, 1.0f);
                        if(length_squared((From + Dir * t) - BlockerPositions[i]) < BlockRSq)
                                return true;
                }
                return false;
        };
        // The full-world pre-roll is shared by every AimBot/TriggerBot channel
        // which queries this source world during the same tick.
        //   tick t → dist(MyPos, pos[t]) → flightTime = dist/speed (or dist*50/speed)
        //   if flightTime <= t → projectile caught up between (t-1) and t.
        //     Interpolate the exact sub-tick moment via linear interp of flightTime:
        //       u = (prevFlightTime - (t-1)) / (1 - (flightTime - prevFlightTime))
        //     aim at mix(pos[t-1], pos[t], u).
        // Gravity, friction, wall collisions, and hook physics all apply during
        // the pre-roll — prediction matches real server state much better than
        // linear extrapolation on 10+ tick horizons.
        //
        const auto &predPositions = m_LivePrediction.m_aPositions;
        const auto &predValid = m_LivePrediction.m_aValid;
        float projSpeed = 0.0f;
        float projCurvature = 0.0f;
        bool projSpeedPerTick = false; // false = units/sec (gun/grenade), true = units/tick (hook)
        const float HookLaunchOffset = Weapon == 6 ? CCharacterCore::PhysicalSize() * 1.5f : 0.0f;
        bool predictActive = false;

				const int TuneZoneIndex = pLocalChar ? pLocalChar->GetOverriddenTuneZone() : 0;
				const CTuningParams *pT = pGame->m_PredictedWorld.TuningList() &&
					TuneZoneIndex >= 0 && TuneZoneIndex < TuneZone::NUM ?
					pGame->m_PredictedWorld.GetTuning(TuneZoneIndex) : nullptr;
                if(pT)
                {
                        switch(Weapon)
                        {
                        // Gun/Grenade speeds are in units/SECOND (used by CalcPos where Time is in seconds).
                        // flightTicks = ceil(dist * TICKS_PER_SEC / speed)
                        case WEAPON_GUN:     projSpeed = pT->m_GunSpeed;     projSpeedPerTick = false; break;
                        case WEAPON_GRENADE:
                                projSpeed = pT->m_GrenadeSpeed;
                                projCurvature = pT->m_GrenadeCurvature;
                                projSpeedPerTick = false;
                                break;
                        // Hook speed is in units/TICK (m_HookPos += HookDir * HookFireSpeed per Tick()).
                        // flightTicks = ceil(dist / speed)
                        case 6:              projSpeed = pT->m_HookFireSpeed; projSpeedPerTick = true; break;
                        default:             break; // instant weapons (hammer/shotgun/laser/ninja) — no predict
                        }
                        if(projSpeed > 1.0f)
                                predictActive = true;
                }
        if(predictActive)
                predictActive = PreparePrediction(pGame->m_PredictedWorld, LocalId, m_LivePrediction, false);

        // v1.56.263: predict-aware jitter re-timing, shared by BOTH jitter modes.
        //
        // The projectile is a STRAIGHT shot to a fixed aim point Cand: it arrives
        // at time T(Cand) = |Cand - MyPos| / speed. For a guaranteed hit the aim
        // must satisfy the fixed point  Cand = pos(T(Cand)) + JOff  — the
        // projectile then passes exactly |JOff| (<= hbR) away from the target
        // center at the moment of arrival. Solved by fixed-point iteration over
        // the pre-rolled position table (sub-tick interpolated):
        //   Cand_{k+1} = pos(|Cand_k - MyPos| / speed) + JOff
        // The old v1.56.249 chase-walk modeled the projectile as RE-AIMING at the
        // moving jittered point every tick — only an approximation of the ballistic
        // straight shot — and the raycast-angle jitter mode had NO timing pass at
        // all, so both could miss a moving target by 1-3 ticks of travel.
        auto PredJitAim = [&](int TargetIdx, const vec2 &SeedCenter, const vec2 &JOff) -> vec2 {
                if(Weapon == WEAPON_GRENADE)
                {
                        vec2 ImpactPoint, AimVector;
                        float FlightTicks;
                        if(KxPredictGrenadeIntercept(predPositions[TargetIdx], MAX_PREDICT_TICKS, MyPos,
                                   projSpeed, projCurvature, JOff, ImpactPoint, AimVector, FlightTicks))
                                return MyPos + AimVector;
                        return SeedCenter + JOff;
                }
                vec2 Cand = SeedCenter + JOff;
                for(int Iter = 0; Iter < 8; Iter++)
                {
                        float T = std::max(0.0f, length(Cand - MyPos) - HookLaunchOffset);
                        if(projSpeedPerTick)
                                T = T / projSpeed;
                        else
                                T = T * (float)SERVER_TICK_SPEED / projSpeed;
                        if(T < 0.0f)
                                T = 0.0f;
                        if(T > (float)MAX_PREDICT_TICKS)
                                T = (float)MAX_PREDICT_TICKS;
                        const int t = (int)T;
                        const int tNext = (t < MAX_PREDICT_TICKS) ? t + 1 : t;
                        const float u = T - (float)t;
                        const vec2 NewCand = mix(predPositions[TargetIdx][t], predPositions[TargetIdx][tNext], u) + JOff;
                        if(length(NewCand - Cand) < 0.05f)
                        {
                                Cand = NewCand;
                                break;
                        }
                        Cand = NewCand;
                }
                return Cand;
        };

        for(int i = 0; i < MAX_CLIENTS; i++)
        {
                if(i == LocalId)
                        continue;
                if(!PassesFilters(i, LocalId, Settings))
                        continue;
                CCharacter *pTargetChar = pGame->m_PredictedWorld.GetCharacterById(i);
                if(!pTargetChar)
                        continue;
                vec2 prevPos = vec2((float)pGame->m_Snap.m_aCharacters[i].m_Prev.m_X, (float)pGame->m_Snap.m_aCharacters[i].m_Prev.m_Y);
                vec2 curPos = vec2((float)pGame->m_Snap.m_aCharacters[i].m_Cur.m_X, (float)pGame->m_Snap.m_aCharacters[i].m_Cur.m_Y);
                float intra = pGame->Client()->IntraGameTick(g_Config.m_ClDummy);
                vec2 targetCenter = mix(prevPos, curPos, intra);
                // v1.56.194: Real Predict — replace targetCenter with the predicted
                // position where the projectile will intersect the target. Walks the
                // pre-rolled position table forward one tick at a time.
                if(predictActive && predValid[i] && Weapon == WEAPON_GRENADE)
                {
                        vec2 predictedPos, aimVector;
                        float flightTicks;
                        if(!KxPredictGrenadeIntercept(predPositions[i], MAX_PREDICT_TICKS, MyPos,
                                   projSpeed, projCurvature, vec2(0, 0), predictedPos, aimVector, flightTicks))
                                continue;
                        targetCenter = predictedPos;
                }
                else if(predictActive && predValid[i])
                {
                        vec2 predictedPos = predPositions[i][0]; // fallback
                        bool foundPrediction = false;
                        float prevFlightTime = -1.0f;
                        for(int t = 0; t <= MAX_PREDICT_TICKS; t++)
                        {
                                const float dist = std::max(0.0f, length(predPositions[i][t] - MyPos) - HookLaunchOffset);
                                if(dist < 1.0f)
                                {
                                        predictedPos = predPositions[i][t];
                                        foundPrediction = true;
                                        break;
                                }
                                const float flightTime = projSpeedPerTick ? dist / projSpeed :
                                        dist * (float)SERVER_TICK_SPEED / projSpeed;
                                if(flightTime <= (float)t)
                                {
                                        if(t == 0 || prevFlightTime < 0.0f)
                                                predictedPos = predPositions[i][t];
                                        else
                                        {
                                                const float denominator = 1.0f - (flightTime - prevFlightTime);
                                                const float u = std::clamp(denominator > 0.001f ?
                                                        (prevFlightTime - (float)(t - 1)) / denominator : 0.5f, 0.0f, 1.0f);
                                                predictedPos = mix(predPositions[i][t - 1], predPositions[i][t], u);
                                        }
                                        foundPrediction = true;
                                        break;
                                }
                                prevFlightTime = flightTime;
                        }
                        if(!foundPrediction)
                                predictedPos = predPositions[i][MAX_PREDICT_TICKS];
                        targetCenter = predictedPos;
                }

                // v1.56.263: InsertCharacter — a player standing on the line
                // physically stops hooks/hammer/projectiles/lasers (they hook/hit
                // the first player touched), so a target behind another player is
                // unreachable and must not be targeted. This visibility check
                // is always applied.
                const float hbR = HB_HITBOX - 1.0f;
                if(!KxAngularTargetPossible(MyPos, AimDir, targetCenter, hbR, Settings.m_Priority, bestScore))
                        continue;
                const float hbDistToMe = distance(MyPos, targetCenter);
                const float hbToMeAngle = atan2f(MyPos.y - targetCenter.y, MyPos.x - targetCenter.x);
                float hbArc = pi;
                if(hbDistToMe > hbR)
                        hbArc = acosf(hbR / hbDistToMe);
                constexpr int HB_MAX_SAMPLES = 24;
                const int hbSamples = Weapon == WEAPON_GRENADE ? 1 : HB_MAX_SAMPLES;
                vec2 hbPoints[HB_MAX_SAMPLES];
                if(Weapon == WEAPON_GRENADE)
                        hbPoints[0] = targetCenter;
                else for(int k = 0; k < hbSamples; k++)
                {
                        const float a = hbToMeAngle - hbArc + ((k + 0.5f) * 2.0f * hbArc) / (float)hbSamples;
                        hbPoints[k] = targetCenter + vec2(cosf(a), sinf(a)) * hbR;
                }
                float bestSampleScore = 1e18f;
                float bestSampleDistanceSq = 1e18f;
                bool anyPass = false;
                vec2 sampleAimPoint = targetCenter;
                // v1.56.248: Jitter (raycast-angle mode) — collect ray sample points
                // whose rays HIT the player (visible); a random one is chosen later.
                vec2 aJitHits[HB_MAX_SAMPLES];
                int NumJitHits = 0;
		// Try the actual cursor direction first. It is the exact optimum for
		// angular priority and can pass a zero-width diagonal opening which none
		// of the finite hitbox samples represent.
		if(Weapon != WEAPON_GRENADE)
		{
			vec2 DirectPoint;
			if(KxFindAimRayHitPoint(MyPos, AimDir, targetCenter, hbR, Settings.m_Radius, DirectPoint) &&
				!BlockedByCharacter(i, MyPos, DirectPoint) && IsVisible(MyPos, DirectPoint))
			{
				float DirectScore;
				if(Settings.m_Priority == 0)
					DirectScore = 0.0f;
				else if(Settings.m_Priority == 1)
					DirectScore = length_squared((DirectPoint - MyPos) - AimPos);
				else
					DirectScore = length_squared(DirectPoint - MyPos);
				const float DirectDistanceSq = length_squared(DirectPoint - MyPos);
				if(KxAimScoreIsBetter(Settings.m_Priority, DirectScore, DirectDistanceSq, bestSampleScore, bestSampleDistanceSq))
				{
					bestSampleScore = DirectScore;
					bestSampleDistanceSq = DirectDistanceSq;
					anyPass = true;
					sampleAimPoint = Settings.m_UseAngle ? DirectPoint : targetCenter;
					if(Settings.m_Jitter > 0.0f && Settings.m_UseAngle)
						aJitHits[NumJitHits++] = DirectPoint;
				}
				if(anyPass && AnyOnly)
				{
					outAimPoint = sampleAimPoint;
					return i;
				}
			}
		}
		const bool DirectIsBestAngle = anyPass && Settings.m_Priority == 0 && Weapon != WEAPON_GRENADE;
				for(int s = 0; s < hbSamples && !DirectIsBestAngle; s++)
                {
                        vec2 sp = hbPoints[s];
                        vec2 toSample = sp - MyPos;
                        float dist = length(toSample);
                        if(dist > Settings.m_Radius || dist < 1.0f)
                                continue;
                        vec2 aimPoint = sp;
                        vec2 visiblePoint = sp;
                        if(Weapon == WEAPON_GRENADE && predictActive && predValid[i])
                        {
                                vec2 impactPoint, aimVector;
                                float flightTicks;
                                if(!KxPredictGrenadeIntercept(predPositions[i], MAX_PREDICT_TICKS, MyPos,
                                           projSpeed, projCurvature, sp - targetCenter, impactPoint, aimVector, flightTicks))
                                        continue;
                                if(!KxGrenadePathVisible(GameClient()->Collision(), MyPos, aimVector,
                                           projSpeed, projCurvature, flightTicks))
                                        continue;
                                aimPoint = MyPos + aimVector;
                                visiblePoint = impactPoint;
                                toSample = aimVector;
                        }
                        vec2 dir = normalize(toSample);
                        float angleDiff = atan2f(fabsf(AimDir.x * dir.y - AimDir.y * dir.x), dot(AimDir, dir));
                        if(angleDiff > halfFovRad)
                                continue;
				float score;
				if(Settings.m_Priority == 0)
					score = angleDiff;
				else if(Settings.m_Priority == 1)
					score = length_squared((sp - MyPos) - AimPos);
				else
					score = dist * dist;
				const float SampleDistanceSq = length_squared(toSample);
				if(!KxAimScoreIsBetter(Settings.m_Priority, score, SampleDistanceSq, bestSampleScore, bestSampleDistanceSq) &&
					!(Settings.m_Jitter > 0.0f && Settings.m_UseAngle))
					continue;
                        bool visible = false;
                        vec2 rayHitPoint = visiblePoint;
                        if(Weapon == WEAPON_GRENADE && predictActive && predValid[i])
	                                visible = !BlockedByCharacter(i, MyPos, visiblePoint);
                        else
	                                visible = !BlockedByCharacter(i, MyPos, visiblePoint) && IsVisible(MyPos, visiblePoint);
                        if(visible)
                        {
                                // v1.56.248: Jitter — remember this hitting ray (raycast-angle mode).
                                if(Settings.m_Jitter > 0.0f && Settings.m_UseAngle && NumJitHits < HB_MAX_SAMPLES)
                                        aJitHits[NumJitHits++] = sp;
				if(KxAimScoreIsBetter(Settings.m_Priority, score, SampleDistanceSq, bestSampleScore, bestSampleDistanceSq))
				{
					bestSampleScore = score;
					bestSampleDistanceSq = SampleDistanceSq;
					anyPass = true;
                                        sampleAimPoint = Weapon == WEAPON_GRENADE ? aimPoint :
                                                (Settings.m_UseAngle ? rayHitPoint : targetCenter);
                                }
                        }
                }
                vec2 edgeAimPoint;
			const auto TraceCandidate = [this](const CCollision *pCol, const vec2 &From, const vec2 &To) {
				return TraceHookCached(pCol, From, To);
			};
			if(!anyPass && KxFindEdgeScannerPoint(GameClient()->Collision(), MyPos, targetCenter, Settings.m_Radius, TraceCandidate, edgeAimPoint))
                {
                        const vec2 ToEdge = edgeAimPoint - MyPos;
                        const float EdgeDist = length(ToEdge);
                        const float EdgeAngle = atan2f(ToEdge.y, ToEdge.x);
                        const float EdgeAngleDiff = fabsf(atan2f(sinf(myAngle - EdgeAngle), cosf(myAngle - EdgeAngle)));
                        if(EdgeDist <= Settings.m_Radius && EdgeAngleDiff <= halfFovRad &&
                                !BlockedByCharacter(i, MyPos, edgeAimPoint))
                        {
                                float EdgeScore;
				if(Settings.m_Priority == 0)
						EdgeScore = EdgeAngleDiff;
				else if(Settings.m_Priority == 1)
		                                        EdgeScore = length_squared((edgeAimPoint - MyPos) - AimPos);
                                else
	                                        EdgeScore = EdgeDist * EdgeDist;
				const float EdgeDistanceSq = length_squared(ToEdge);
				if(KxAimScoreIsBetter(Settings.m_Priority, EdgeScore, EdgeDistanceSq, bestSampleScore, bestSampleDistanceSq))
				{
					bestSampleScore = EdgeScore;
					bestSampleDistanceSq = EdgeDistanceSq;
					anyPass = true;
                                        sampleAimPoint = edgeAimPoint;
                                }
                        }
                }
                if(AnyOnly && anyPass)
                {
                        outAimPoint = sampleAimPoint;
                        return i;
                }
				if(anyPass && KxAimScoreIsBetter(Settings.m_Priority, bestSampleScore, bestSampleDistanceSq, bestScore, bestScoreDistanceSq))
				{
					bestScore = bestSampleScore;
					bestScoreDistanceSq = bestSampleDistanceSq;
					bestTarget = i;
                        bestAimPoint = sampleAimPoint;
                        // v1.56.248: Jitter — randomize the aim point inside the player
                        // hitbox. Jitter scales how much of the hitbox radius is used.
                        if(Settings.m_Jitter > 0.0f)
                        {
                                const float JitScale = Settings.m_Jitter / 100.0f;
                                if(Weapon == 6 && pHookJitter)
                                {
                                        vec2 JOff;
                                        if(pHookJitter->m_Valid && pHookJitter->m_TargetId == i &&
                                                fabsf(pHookJitter->m_JitterScale - JitScale) < 0.001f &&
                                                pHookJitter->m_UseAngle == Settings.m_UseAngle)
                                                JOff = pHookJitter->m_Offset;
                                        else
                                        {
                                                bool HaveOffset = false;
                                                if(Settings.m_UseAngle && NumJitHits > 0)
                                                {
                                                        const vec2 HitSp = aJitHits[rand() % NumJitHits];
                                                        vec2 RayDir = HitSp - MyPos;
                                                        const float HitDist = length(RayDir);
                                                        if(HitDist > 0.5f)
                                                        {
                                                                RayDir = RayDir / HitDist;
                                                                const vec2 ToCenter = targetCenter - MyPos;
                                                                const float Proj = dot(ToCenter, RayDir);
                                                                const float HalfChordSq = hbR * hbR -
                                                                        (length_squared(ToCenter) - Proj * Proj);
                                                                const float HalfChord = HalfChordSq > 0.0f ?
                                                                        sqrtf(HalfChordSq) : 0.0f;
                                                                const float Off = (((float)rand() / (float)RAND_MAX) * 2.0f - 1.0f) *
                                                                        HalfChord * JitScale;
                                                                JOff = MyPos + RayDir * (Proj + Off) - targetCenter;
                                                                HaveOffset = true;
                                                        }
                                                }
                                                if(!HaveOffset)
                                                {
                                                        const float JAng = ((float)rand() / (float)RAND_MAX) * pi * 2.0f;
                                                        const float JMag = ((float)rand() / (float)RAND_MAX) * hbR * JitScale;
                                                        JOff = vec2(cosf(JAng), sinf(JAng)) * JMag;
                                                }
                                                pHookJitter->m_Valid = true;
                                                pHookJitter->m_TargetId = i;
                                                pHookJitter->m_Offset = JOff;
                                                pHookJitter->m_JitterScale = JitScale;
                                                pHookJitter->m_UseAngle = Settings.m_UseAngle;
                                        }
                                        const vec2 BaseAim = bestAimPoint;
                                        const vec2 Cand = predictActive && predValid[i] ?
                                                PredJitAim(i, targetCenter, JOff) : targetCenter + JOff;
                                        bestAimPoint = IsVisible(MyPos, Cand) && !BlockedByCharacter(i, MyPos, Cand) ?
                                                Cand : BaseAim;
                                }
                                else if(Settings.m_UseAngle)
                                {
                                        // Pick a ray that already intersects the target, then jitter
                                        // along its hitbox chord. Predict the same impact-time offset.
                                        if(NumJitHits > 0)
                                        {
                                                const vec2 HitSp = aJitHits[rand() % NumJitHits];
                                                vec2 RayDir = HitSp - MyPos;
                                                const float HitDist = length(RayDir);
                                                if(HitDist > 0.5f)
                                                {
                                                        RayDir = RayDir / HitDist;
                                                        const vec2 ToCenter = targetCenter - MyPos;
                                                        const float Proj = dot(ToCenter, RayDir);
                                                        const float HalfChordSq = hbR * hbR - (length_squared(ToCenter) - Proj * Proj);
                                                        const float HalfChord = HalfChordSq > 0.0f ? sqrtf(HalfChordSq) : 0.0f;
                                                        const float Off = (((float)rand() / (float)RAND_MAX) * 2.0f - 1.0f) * HalfChord * JitScale;
                                                        const vec2 RayAim = MyPos + RayDir * (Proj + Off);
                                                        if(predictActive && predValid[i])
                                                        {
                                                                const vec2 JOff = RayAim - targetCenter;
                                                                bestAimPoint = PredJitAim(i, targetCenter, JOff);
                                                        }
                                                        else
                                                                bestAimPoint = RayAim;
                                                }
                                        }
                                }
                                else
                                {
                                        // Normal mode — random offset inside the hitbox with visibility
                                        // retries (the candidate must be visible, otherwise
                                        // the shot would fly into a wall). If no candidate passes, the
                                        // exact (unjittered) aim is kept.
                                        // v1.56.263: with Predict on the offset is re-timed through
                                        // PredJitAim so the projectile arrives when the target is exactly
                                        // JOff away from its center — an in-hitbox pass instead of the old
                                        // chase approximation that lagged 1-3 ticks behind a fast target.
                                        const vec2 BaseAim = bestAimPoint;
                                        for(int Attempt = 0; Attempt < 4; Attempt++)
                                        {
                                                const float JAng = ((float)rand() / (float)RAND_MAX) * pi * 2.0f;
                                                const float JMag = ((float)rand() / (float)RAND_MAX) * hbR * JitScale;
                                                const vec2 JOff = vec2(cosf(JAng), sinf(JAng)) * JMag;
                                                vec2 Cand = BaseAim + JOff;
                                                if(predictActive && predValid[i])
                                                        Cand = PredJitAim(i, targetCenter, JOff);
                                                 const bool Visible = Weapon == WEAPON_GRENADE && predictActive && predValid[i] ?
                                                         KxGrenadePathVisible(GameClient()->Collision(), MyPos, Cand - MyPos,
                                                                 projSpeed, projCurvature,
                                                                 std::max(0.0f, length(Cand - MyPos) - CCharacterCore::PhysicalSize() * 0.75f) *
                                                                         (float)SERVER_TICK_SPEED / projSpeed) :
                                                         IsVisible(MyPos, Cand);
                                                 if(Visible && !BlockedByCharacter(i, MyPos, Cand))
                                                {
                                                        bestAimPoint = Cand;
                                                        break;
                                                }
                                                if(Attempt == 3)
                                                        bestAimPoint = BaseAim;
                                        }
                                }
                        }
                }
        }
        outAimPoint = bestAimPoint;
        return bestTarget;
}

bool CAimBot::IsVisible(const vec2 &From, const vec2 &To)
{
        return !TraceHookCached(GameClient()->Collision(), From, To);
}

// v1.56.263: InsertCharacter — true when another player's hitbox intersects
// the From→To segment. Hook heads and projectiles physically stop on the
// first player they touch (grab/hit radius = ProximityRadius = PhysicalSize
// = 28), so a target standing behind another player is unreachable.
// Blocker positions use the same interpolated snapshot coords as targets.
// v1.56.263: "Use raycast (Show)" endpoint — the drawn ray stops on walls
// AND on players, mirroring the targeting raycast physics (a hook/hit lands
// on the first tee in the way, so drawing the ray through it is misleading).
// v1.56.292: EntityMode != 0 — the ray additionally stops on the first tile of
// the selected Hook entity, so the shown raycast matches the block being
// targeted (freeze/death/others are not hook blockers, the wall clip misses them).
vec2 CAimBot::RayShowEndPoint(const vec2 &From, const vec2 &To, int Weapon, int EntityMode)
{
        vec2 End = To;
        vec2 WallHit;
        if(TraceHookCached(GameClient()->Collision(), From, To, &WallHit))
                End = WallHit;

        if(EntityMode != 0)
        {
                CCollision *pCol = GameClient()->Collision();
                vec2 EntityHit;
                if(KxTraceEntity(pCol, From, End, EntityMode, &EntityHit))
                        End = EntityHit;
        }

        CGameClient *pGame = GameClient();
        const int LocalId = pGame->m_Snap.m_LocalClientId;
        CCharacter *pLocal = pGame->m_PredictedWorld.GetCharacterById(LocalId);
	const float BlockRSq = CCharacterCore::PhysicalSize() * CCharacterCore::PhysicalSize();
        const vec2 Dir = End - From;
        const float LenSq = length_squared(Dir);
        const float intra = pGame->Client()->IntraGameTick(g_Config.m_ClDummy);

        float bestT = -1.0f;
        for(int i = 0; i < MAX_CLIENTS; i++)
        {
                if(i == LocalId)
                        continue;
                if(!pGame->m_aClients[i].m_Active || !pGame->m_Snap.m_aCharacters[i].m_Active)
                        continue;
                CCharacter *pBlocker = pGame->m_PredictedWorld.GetCharacterById(i);
			if(!pBlocker || !pLocal || !KxRayShowBlocksByCharacter(pGame->m_PredictedWorld, Weapon, pBlocker->CanCollide(LocalId)))
				continue;
                const vec2 prevPos((float)pGame->m_Snap.m_aCharacters[i].m_Prev.m_X, (float)pGame->m_Snap.m_aCharacters[i].m_Prev.m_Y);
                const vec2 curPos((float)pGame->m_Snap.m_aCharacters[i].m_Cur.m_X, (float)pGame->m_Snap.m_aCharacters[i].m_Cur.m_Y);
                const vec2 BlockerPos = mix(prevPos, curPos, intra);
                float t = 0.0f;
                if(LenSq > 0.0001f)
                        t = std::clamp(dot(BlockerPos - From, Dir) / LenSq, 0.0f, 1.0f);
                if(bestT >= 0.0f && t >= bestT)
                        continue;
                const vec2 Closest = From + Dir * t;
                if(length_squared(Closest - BlockerPos) < BlockRSq)
                        bestT = t;
        }
        if(bestT >= 0.0f)
                return From + Dir * bestT;
        return End;
}

// v1.56.297: "do not move the aim when the hook already lands on an enabled
// entity" — the guard asks the ENGINE where the hook would land instead of
// marching a hand-rolled ray: IntersectLineTeleHook is the exact collision call
// the real hook flight uses, so its first hit is the tile type the hook
// actually stops on (solid / nohook / freeze / death — through-tiles are
// skipped by the same IsThrough logic).
// Distance accounting follows the two hook reaches (see HOOK_TILE_REACH):
//   * TILES  — the last FULL hook step (~362 at default tuning; the red part
//              of the hook-collision line). A tile hit only on the clamped tip
//              is NOT grabbed by the engine and must not freeze the aim.
//   * PLAYERS — the full hook length (380) is walked while the player grab
//              loop runs, plus the PhysicalSize()+2 grab radius (~410; the
//              yellow tip of the hook-collision line). Players are checked
//              first because the engine's grab beats the ground in a tick.
// Returns true only when that landing belongs to an ENABLED Hook entity block
// (players = the Tee block); non-solid "Others" tiles are never a landing —
// the real hook flies through them.
bool CAimBot::HookAimAlreadyOnEntity(const vec2 &MyPos, const vec2 &AimDir)
{
        CGameClient *pGame = GameClient();
        CCollision *pCol = pGame->Collision();
        if(!pCol)
                return false;
        // Players: full hook length, truncated by the first tile the flight hits
        // (the engine overwrites NewPos with the hit point before the grab loop).
        const vec2 PlayerRayEnd = MyPos + AimDir * GetWeaponRadius(6);
        vec2 PlayerHitPos;
        const bool PlayerHit = TraceHookCached(pCol, MyPos, PlayerRayEnd, &PlayerHitPos);
        const vec2 Stop = (PlayerHit != 0) ? PlayerHitPos : PlayerRayEnd;

        // Players first — the engine's grab beats the ground check in the same tick.
        if(AimBotHookSettings(0).m_Enabled)
        {
                const vec2 Seg = Stop - MyPos;
                const float SegLenSq = length_squared(Seg);
                const float GrabR = CCharacterCore::PhysicalSize() + 2.0f;
                const float GrabSq = GrabR * GrabR;
                const int LocalId = pGame->m_Snap.m_LocalClientId;
                const float intra = pGame->Client()->IntraGameTick(g_Config.m_ClDummy);
                for(int i = 0; i < MAX_CLIENTS; i++)
                {
                        if(i == LocalId)
                                continue;
                        if(!pGame->m_aClients[i].m_Active || !pGame->m_Snap.m_aCharacters[i].m_Active)
                                continue;
                        const vec2 prevPos((float)pGame->m_Snap.m_aCharacters[i].m_Prev.m_X, (float)pGame->m_Snap.m_aCharacters[i].m_Prev.m_Y);
                        const vec2 curPos((float)pGame->m_Snap.m_aCharacters[i].m_Cur.m_X, (float)pGame->m_Snap.m_aCharacters[i].m_Cur.m_Y);
                        CCharacter *pBlocker = pGame->m_PredictedWorld.GetCharacterById(i);
                        if(!pBlocker || !pBlocker->CanCollide(LocalId))
                                continue;
                        const vec2 Pos = mix(prevPos, curPos, intra);
                        float t = 0.0f;
                        if(SegLenSq > 0.0001f)
                                t = std::clamp(dot(Pos - MyPos, Seg) / SegLenSq, 0.0f, 1.0f);
                        if(length_squared((MyPos + Seg * t) - Pos) < GrabSq)
                                return true; // the hook already grabs a player
                }
        }

        // Tiles: only the last full step can attach (the clamped tip cannot).
        vec2 HitPos;
        int HitTile = 0;
        const bool Hit = TraceHookCached(pCol, MyPos, MyPos + AimDir * HOOK_TILE_REACH, &HitPos, &HitTile);
        if(Hit == 0)
                return false; // nothing the hook can land on within reach
        const int EntityMode = KxEntityModeFromTile(HitTile); // engine hit value = game tile index
        return EntityMode == 1 && AimBotHookSettings(EntityMode).m_Enabled;
}

void CAimBot::ApplyAim(int ClientId, const vec2 &MyPos, const SWeaponSettings &Settings, const vec2 &AimPoint)
{
        CGameClient *pGame = GameClient();
        // v1.56.295: the v1.56.294 rounding of the aim offset is reverted — it
        // did not remove the miss.
        vec2 aimOffset = AimPoint - MyPos;
        const float MaxMouseDistance = pGame->m_Controls.GetMaxMouseDistance();
        const float AimDistance = length(aimOffset);
        if(AimDistance > MaxMouseDistance && AimDistance > 0.0f)
                aimOffset *= MaxMouseDistance / AimDistance;

        // v1.56.262: Smooth mode — glide from the CURRENT aim coordinates toward
        // the target (reference: TAS Smooth Fake Aim). Smooth Speed = px per tick.
        // Center Snap rotates the aim AROUND the player center (m_aMousePos is an
        // offset from the tee, so a polar rotation around (0,0) orbits the tee);
        // without it the aim simply travels straight to the target.
        if(Settings.m_AimMode == 3)
        {
                float speed = Settings.m_SmoothSpeed;
                if(speed < 0.1f)
                        speed = 0.1f;
                // v1.56.267: glide exactly N px per game tick (50 Hz). UpdateAimBot
                // runs per render frame, so the step is applied only on the first
                // call of each game tick. The silent channel below is re-asserted
                // on EVERY call: sends are time-based and can land on a repeat
                // call within the same tick — skipping the channel there dropped
                // the silent aim and sent the REAL aim for 1 tick (visible with
                // Show Server-Side Aim).
                static int s_SmoothLastTick = -1;
                const int CurTick = Client()->GameTick(g_Config.m_ClDummy);
                const bool NewTick = (s_SmoothLastTick != CurTick);
                s_SmoothLastTick = CurTick;
                vec2 cur;
                if(Settings.m_Silent)
                {
                        // Silent Smooth: glide the server-side aim independently — it
                        // starts from the visible crosshair ("from current aim coords").
                        if(!m_SilentSmoothInit)
                        {
                                m_SilentSmoothPos = pGame->m_Controls.m_aMousePos[g_Config.m_ClDummy];
                                m_SilentSmoothInit = true;
                        }
                        cur = m_SilentSmoothPos;
                }
                else
                        cur = pGame->m_Controls.m_aMousePos[g_Config.m_ClDummy];

                if(NewTick)
                {
                        m_SmoothPredictPrev = cur;
                        const float dist = length(aimOffset - cur);
                        if(dist <= speed)
                                cur = aimOffset;
                        else if(Settings.m_SmoothCenterSnap && length(cur) > 0.5f && length(aimOffset) > 0.5f)
                        {
                                // Polar glide: rotate along the shortest arc (arc step ~= speed
                                // px) and move the radius toward the target radius by speed px.
                                const float a0 = atan2f(cur.y, cur.x);
                                const float a1 = atan2f(aimOffset.y, aimOffset.x);
                                float dA = atan2f(sinf(a1 - a0), cosf(a1 - a0));
                                const float maxRot = speed / std::max(length(cur), 1.0f);
                                dA = std::clamp(dA, -maxRot, maxRot);
                                float len = length(cur);
                                const float maxLen = speed;
                                len += std::clamp(length(aimOffset) - len, -maxLen, maxLen);
                                cur = vec2(cosf(a0 + dA), sinf(a0 + dA)) * len;
                        }
                        else
                                cur = cur + normalize(aimOffset - cur) * speed;

                        // v1.56.276: Smooth Predict — publish prev/cur for the
                        // render-side interpolation (controls.cpp OnRender).
                        m_SmoothPredictCurr = cur;
                        m_SmoothPredictTick = CurTick;

                        if(Settings.m_Silent)
                                m_SilentSmoothPos = cur;
                        else
                                pGame->m_Controls.m_aMousePos[g_Config.m_ClDummy] = cur;
                }

                if(Settings.m_Silent)
                {
                        pGame->m_Controls.m_SilentAimActive = true;
                        pGame->m_Controls.m_SilentAimOffset = cur;
                }
                return;
        }

        m_SilentSmoothInit = false;

        if(Settings.m_Silent)
        {
                // Silent: do NOT change m_aMousePos (visible crosshair stays where the
                // player aims). Set the silent aim override flag — SnapInput
                // (controls.cpp) will use this offset for m_TargetX/Y right before
                // sending to server. Same channel as Laser Unfreeze silent.
                pGame->m_Controls.m_SilentAimActive = true;
                pGame->m_Controls.m_SilentAimOffset = aimOffset;
                return;
        }

        if(Settings.m_AimMode == 0) // Edge — 1-tick snap, restored on the next tick
        {
                if(!m_AimEdgeRestore)
                {
                        m_AimEdgeRestore = true;
                        m_AimEdgeRestorePos = pGame->m_Controls.m_aMousePos[g_Config.m_ClDummy];
                }
                pGame->m_Controls.m_aMousePos[g_Config.m_ClDummy] = aimOffset;
                return;
        }

        // Trigger (1) or Always (2) — move visible crosshair permanently
        // TODO: remove ghost when show for me — visible crosshair moves to
        // aimbot aim, but for a few frames the player's real angle flickers
        // through. Same issue as fake aim showForMe before v1.56.135 sync.
        pGame->m_Controls.m_aMousePos[g_Config.m_ClDummy] = aimOffset;
}

void CAimBot::FireWeapon()
{
        CNetObj_PlayerInput *pInput = &GameClient()->m_Controls.m_aInputData[g_Config.m_ClDummy];
        pInput->m_Fire = KxTbFirePress(pInput->m_Fire);
}

void CAimBot::DoHook()
{
        GameClient()->m_Controls.m_aInputData[g_Config.m_ClDummy].m_Hook = 1;
}

void CAimBot::UpdateAimBot()
{
        CGameClient *pGame = GameClient();
        // v1.56.262: Edge mode — restore the crosshair snapped last tick FIRST,
        // before any early return, so a pending 1-tick snap can never stick the aim.
        if(m_AimEdgeRestore)
        {
                m_AimEdgeRestore = false;
                pGame->m_Controls.m_aMousePos[g_Config.m_ClDummy] = m_AimEdgeRestorePos;
        }
        int LocalId = pGame->m_Snap.m_LocalClientId;
        if(LocalId < 0)
                return;
        CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(LocalId);
        if(!pChar)
                return;

        int weapon = pChar->GetActiveWeapon();
        const CNetObj_PlayerInput &Input = pGame->m_Controls.m_aInputData[g_Config.m_ClDummy];
        bool fire = (Input.m_Fire & 1) != 0;
        bool hook = Input.m_Hook != 0;
        if(!hook && m_PrevHook)
                for(auto &State : m_aHookJitter)
                        State.m_Valid = false;
        vec2 MyPos = pChar->Core()->m_Pos;
        vec2 AimPos = pGame->m_Controls.m_aMousePos[g_Config.m_ClDummy];
        vec2 AimDir = normalize(AimPos);
        if(length(AimDir) < 0.001f)
                AimDir = vec2(1, 0);

        // per-weapon pause checks below.
        const bool WeFrozen = (pChar->m_FreezeTime > 0) || pChar->Core()->m_DeepFrozen;

        // v1.56.276: Auto Switch Weapon — if the held weapon's aimbot has no
        // target in its zone, switch to the nearest enabled weapon with Auto
        // Switch on that does have one (hook can't be switched to, so only
        // weapons 0-5 are candidates).
        {
                bool curHasTarget = false;
                if(weapon >= 0 && weapon < NUM_WEAPONS_AIM - 1 && m_AimBotWeapons[weapon].m_Enabled)
                {
                        vec2 curPt;
                        curHasTarget = FindTarget(m_AimBotWeapons[weapon], weapon, LocalId, MyPos, AimDir, AimPos, curPt, 0, true) >= 0;
                }
                if(!curHasTarget)
                {
                        int bestWeapon = -1;
                        float bestDistSq = 0.0f;
                        for(int w = 0; w < NUM_WEAPONS_AIM - 1; w++)
                        {
                                if(!m_AimBotWeapons[w].m_Enabled || !m_AimBotWeapons[w].m_AutoSwitchWeapon)
                                        continue;
                                // switch target while we are frozen.
                                if(m_AimBotWeapons[w].m_OffWhileFreeze && (WeFrozen || (m_AimBotWeapons[w].m_FngFreeze && weapon == WEAPON_NINJA)))
                                        continue;
                                vec2 pt;
                                const int t = FindTarget(m_AimBotWeapons[w], w, LocalId, MyPos, AimDir, AimPos, pt);
                                if(t < 0)
                                        continue;
                                const float distSq = length_squared(pGame->m_aClients[t].m_RenderPos - MyPos);
                                if(bestWeapon < 0 || distSq < bestDistSq)
                                {
                                        bestWeapon = w;
                                        bestDistSq = distSq;
                                }
                        }
                        if(bestWeapon >= 0)
                                pGame->m_Controls.m_aInputData[g_Config.m_ClDummy].m_WantedWeapon = bestWeapon + 1;
                }
        }

        // Edge (0) and Trigger (1) both trigger on willFire — 1-tick CopyWorld
        // prediction (same technique as fake aim in controls.cpp). This catches
        // every real shot (including auto-fire during reload), not just the rising
        // edge of m_Fire. Edge snaps the crosshair for exactly 1 tick (ApplyAim
        // schedules the restore), Trigger moves it permanently. Always (2) and
        // Smooth (3) run every tick; Smooth glides the crosshair toward the target.
        // Silent (separate toggle) routes the aim through the invisible silent
        // channel instead of the visible crosshair — orthogonal to the Mode.
        // Hook (weapon 6) has no reload cadence, so Edge/Trigger use edge on m_Hook.
        bool willFire = false;
        bool needWillFire = weapon >= 0 && weapon < NUM_WEAPONS_AIM - 1
                && m_AimBotWeapons[weapon].m_Enabled
                && (m_AimBotWeapons[weapon].m_AimMode == 0 || m_AimBotWeapons[weapon].m_AimMode == 1);
        if(needWillFire)
        {
                int tickBefore = pChar->GetAttackTick();
                CGameWorld FutureWorld;
                FutureWorld.CopyWorld(&pGame->m_PredictedWorld);
                if(CCharacter *pFuture = FutureWorld.GetCharacterById(LocalId))
                {
                        CNetObj_PlayerInput FutureInput = Input;
                        pFuture->OnDirectInput(&FutureInput);
                        FutureWorld.m_GameTick = FutureWorld.GameTick() + 1;
                        pFuture->OnPredictedInput(&FutureInput);
                        FutureWorld.Tick();
                        if(CCharacter *pAfter = FutureWorld.GetCharacterById(LocalId))
                        {
                                if(pAfter->GetAttackTick() != tickBefore)
                                        willFire = true;
                        }
                }
        }

        bool SmoothSilentApplied = false;

        // Active weapon (0-5)
        if(weapon >= 0 && weapon < NUM_WEAPONS_AIM - 1 && m_AimBotWeapons[weapon].m_Enabled)
        {
                const SWeaponSettings &s = m_AimBotWeapons[weapon];
                // is paused while we are frozen (ninja counts as frozen when
                // this weapon's FNG Freeze is on).
                const bool FreezePaused = s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && weapon == WEAPON_NINJA));
                // Mode: Edge/Trigger use willFire; Always/Smooth run every tick.
                bool trigger = (s.m_AimMode >= 2) ? true : willFire;
                if(trigger && !FreezePaused)
                {
                        vec2 aimPt; int t = FindTarget(s, weapon, LocalId, MyPos, AimDir, AimPos, aimPt);
                        if(t >= 0)
                        {
                                ApplyAim(t, MyPos, s, aimPt);
                                if(s.m_AimMode == 3 && s.m_Silent)
                                        SmoothSilentApplied = true;
                        }
                }
        }
        // Hook (6): v1.56.294 — every ENABLED hook block is an active channel:
        // channel 0 (Tee) targets players through the Hook weapon block,
        // channels 1..5 the per-entity blocks. The Entity Mode dropdown only
        // picks the block that is being edited; several entities can be active
        // at once. Edge/Trigger use the hook edge (hook has no reload cadence),
        // Always/Smooth run every tick. The aim goes to the channel candidate
        // closest to the crosshair, and it is left alone while the current aim
        // already reaches an enabled entity (the check runs BEFORE target
        // selection, so on the block the bot never touches the angle).
        // v1.56.296: a hook fired by the TriggerBot gets its aim applied by the
        // TriggerBot channel itself on the press tick (the edge read here would
        // arrive after the press — see UpdateTriggerBotChannel).
        bool AnyHookChannel = false;
        for(int EntityMode = 0; EntityMode <= NUM_HOOK_ENTITIES && !AnyHookChannel; EntityMode++)
                AnyHookChannel = AimBotHookSettings(EntityMode).m_Enabled;
        // The current ray can already touch a tee while still missing its
        // future position. Do not let the current-hit guard suppress hook
        // prediction in that case; Predict must keep updating the lead while
        // the aim is already on the moving tee.
        const bool HookPredictEnabled = AimBotHookSettings(0).m_Enabled;
        if(AnyHookChannel && (HookPredictEnabled || !HookAimAlreadyOnEntity(MyPos, AimDir)))
        {
                const float myAngle = atan2f(AimDir.y, AimDir.x);
                int bestChannel = -1;
                int bestTarget = -1;
                float bestAngle = 1e18f;
                vec2 bestPt = vec2(0, 0);
                for(int EntityMode = 0; EntityMode <= NUM_HOOK_ENTITIES; EntityMode++)
                {
                        const SWeaponSettings &s = AimBotHookSettings(EntityMode);
                        if(!s.m_Enabled)
                                continue;
                        // is paused while we are frozen (this block's FNG Freeze applies to the Tee block).
                        if(s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && weapon == WEAPON_NINJA)))
                                continue;
                        bool trigger = (s.m_AimMode >= 2) ? true : (hook && !m_PrevHook);
                        if(!trigger)
                                continue;
                        vec2 aimPt;
                        const int t = FindTarget(s, 6, LocalId, MyPos, AimDir, AimPos, aimPt, EntityMode, false,
                                &m_aHookJitter[EntityMode]);
                        if(t < 0)
                                continue;
                        const vec2 toAim = aimPt - MyPos;
                        if(length_squared(toAim) < 0.0001f)
                                continue;
                        const float ang = fabsf(atan2f(sinf(myAngle - atan2f(toAim.y, toAim.x)), cosf(myAngle - atan2f(toAim.y, toAim.x))));
                        if(bestChannel < 0 || ang < bestAngle)
                        {
                                bestChannel = EntityMode;
                                bestTarget = t;
                                bestAngle = ang;
                                bestPt = aimPt;
                        }
                }
                if(bestChannel >= 0)
                {
                        const SWeaponSettings &s = AimBotHookSettings(bestChannel);
                        ApplyAim(bestTarget, MyPos, s, bestPt);
                        if(s.m_AimMode == 3 && s.m_Silent)
                                SmoothSilentApplied = true;
                }
        }
        // v1.56.266: silent Smooth glides a VIRTUAL aim — restart it from the aim
        // actually sent to the server whenever the glide is interrupted (target
        // left FOV, weapon disabled, no trigger), so re-acquisition starts from
        // the current real aim instead of a stale virtual position.
        if(!SmoothSilentApplied)
                m_SilentSmoothInit = false;
        m_PrevFire = fire;
        m_PrevHook = hook;
}

void CAimBot::OnManualHookRelease(int Dummy)
{
        if(GameClient()->m_Tas.IsJoined())
        {
                ++m_PgManualHookReleases;
                return;
        }
        if(Dummy >= 0 && Dummy < MAX_DUMMIES)
                ++m_aManualHookReleases[Dummy];
}

void CAimBot::ReleaseTriggerChannelInput(STriggerChannelState &State, CNetObj_PlayerInput &Input, bool HookChannel, int BaseFire)
{
        if(!State.m_InputHeld && !State.m_WasActive && State.m_ReleaseTick < 0)
                return;
        if(HookChannel)
                Input.m_Hook = 0;
        else
                Input.m_Fire = KxTbFireRelease(BaseFire);
        State.m_InputHeld = false;
}

void CAimBot::StopTriggerChannel(STriggerChannelState &State, CNetObj_PlayerInput &Input, bool HookChannel, int BaseFire)
{
        ReleaseTriggerChannelInput(State, Input, HookChannel, BaseFire);
        State = STriggerChannelState{};
}

void CAimBot::ReleaseLiveTriggerBot()
{
        CNetObj_PlayerInput &Input = GameClient()->m_Controls.m_aInputData[g_Config.m_ClDummy];
        for(auto &State : m_aTriggerBotFireStates)
                StopTriggerChannel(State, Input, false, Input.m_Fire);
        for(auto &State : m_TriggerBotHookStates)
                StopTriggerChannel(State, Input, true, Input.m_Fire);
}

// Manual hook release (the user let go of the +hook key): stop holding the
// current Tee target until the target changes or leaves the zone. Shared by
// every TriggerMode of the Tee hook channel.
bool CAimBot::UpdateManualHookRelease(STriggerChannelState &State, int Target, unsigned ManualReleases)
{
        if(State.m_ManualReleaseSeen != ManualReleases)
        {
                State.m_ManualReleaseSeen = ManualReleases;
                if(Target >= 0 && State.m_WasActive)
                {
                        State.m_ManualReleaseBlocked = true;
                        State.m_LastTargetId = Target;
                        State.m_ForcedReleaseTick = -1;
                        State.m_HookWasAttachedToTarget = false;
                }
                else if(Target < 0 && State.m_InputHeld)
                {
                        // hold_always keeps the hook held after the target left the
                        // zone, but an explicit manual release must cancel that hold
                        // instead of re-pressing on the next tick (which would shoot
                        // a fresh hook toward the crosshair).
                        State.m_ManualReleaseBlocked = false;
                        State.m_WasActive = false;
                        State.m_HoldAlwaysWaitingForTarget = false;
                        State.m_LastTargetId = -1;
                        return true;
                }
        }
        if(State.m_ManualReleaseBlocked)
        {
                if(Target < 0 || Target != State.m_LastTargetId)
                {
                        State.m_ManualReleaseBlocked = false;
                        State.m_WasActive = false;
                        State.m_LastTargetId = Target;
                        State.m_LatencyPending = false;
                        State.m_LatencyCounter = 0;
                }
                else
                        return true;
        }
        return false;
}

// Returns -1 for the existing no-target behavior, 0 for release, 1 for
// hold, or 2 for a new press that must receive the launch aim.
int CAimBot::UpdateTeeHookHold(STriggerChannelState &State, const CCharacterCore &Core, int Target, int Tick, int Mode)
{
        if(State.m_ForcedReleaseTick >= 0)
        {
                // Keep the hook released until prediction has processed the
                // release and returned the core to IDLE; a tick boundary alone
                // does not guarantee the hook can be launched again yet.
                if(Tick <= State.m_ForcedReleaseTick || Core.m_HookState != HOOK_IDLE)
                        return 0;
                State.m_ForcedReleaseTick = -1;
                State.m_HookWasAttachedToTarget = false;
                if(Target >= 0)
                        State.m_HoldAlwaysWaitingForTarget = false;
                return Target >= 0 ? 2 : 0;
        }

        const bool Grabbed = Core.m_HookState == HOOK_GRABBED;
        const bool AttachedToPlayer = Grabbed && Core.HookedPlayer() >= 0;
        const bool WrongAttachment = Target >= 0 && Grabbed && Core.HookedPlayer() != Target;
        const bool Expiring = AttachedToPlayer && !Core.m_EndlessHook &&
                Core.m_HookTick > SERVER_TICK_SPEED + SERVER_TICK_SPEED / 5;
        const bool Expired = State.m_HookWasAttachedToTarget && Core.m_HookState == HOOK_RETRACTED;
        if(WrongAttachment || Expiring || Expired)
        {
                State.m_HookWasAttachedToTarget = false;
                if(Target >= 0 || Mode == 2)
                {
                        State.m_ForcedReleaseTick = Tick;
                        State.m_HoldAlwaysWaitingForTarget = Target < 0;
                        return 0;
                }
        }
        if(Target < 0)
        {
                if(Mode == 2 && State.m_HoldAlwaysWaitingForTarget)
                        return 0;
                State.m_LastTargetId = -1;
                return -1;
        }
        if(Grabbed && Core.HookedPlayer() == Target)
                State.m_HookWasAttachedToTarget = true;
        State.m_LastTargetId = Target;
        if(State.m_HoldAlwaysWaitingForTarget)
        {
                State.m_HoldAlwaysWaitingForTarget = false;
                return 2;
        }
        return State.m_WasActive ? 1 : 2;
}

void CAimBot::UpdateTriggerBot()
{
        CGameClient *pGame = GameClient();
        const int CurTick = Client()->GameTick(g_Config.m_ClDummy);
        // OnUpdate runs every rendered frame while the game tick only advances
        // 50 times per second. TriggerBot channels mutate edge/latency/release
        // state, so run them exactly once per game tick.
        if(m_TriggerBotLastTick == CurTick)
                return;
        m_TriggerBotLastTick = CurTick;

        CNetObj_PlayerInput &Input = pGame->m_Controls.m_aInputData[g_Config.m_ClDummy];
        int LocalId = pGame->m_Snap.m_LocalClientId;
        CCharacter *pChar = LocalId >= 0 ? pGame->m_PredictedWorld.GetCharacterById(LocalId) : nullptr;
        if(!pChar)
        {
                for(auto &State : m_aTriggerBotFireStates)
                        StopTriggerChannel(State, Input, false, Input.m_Fire);
                for(auto &State : m_TriggerBotHookStates)
                        StopTriggerChannel(State, Input, true, Input.m_Fire);
                return;
        }
        int weapon = pChar->GetActiveWeapon();
        vec2 MyPos = pChar->Core()->m_Pos;
        vec2 AimPos = pGame->m_Controls.m_aMousePos[g_Config.m_ClDummy];
        vec2 AimDir = normalize(AimPos);
        if(length(AimDir) < 0.001f)
                AimDir = vec2(1, 0);

        // per-weapon pause checks below.
        const bool WeFrozen = (pChar->m_FreezeTime > 0) || pChar->Core()->m_DeepFrozen;

        // v1.56.276: Auto Switch Weapon — if the held weapon's triggerbot has no
        // target in its zone, switch to the nearest enabled weapon with Auto
        // Switch on that does have one. Runs BEFORE the held-weapon gates so it
        // also works while the current weapon's triggerbot is disabled.
        // v1.56.292: only real weapons (0..5) are candidates — the Hook entry is
        // not a held weapon and cannot be switched to.
        {
                bool curHasTarget = false;
                if(weapon >= 0 && weapon < NUM_WEAPONS_TRIGGER - 1 && m_TriggerBotWeapons[weapon].m_Enabled)
                {
                        vec2 curPt;
                        curHasTarget = FindTarget(m_TriggerBotWeapons[weapon], weapon, LocalId, MyPos, AimDir, AimPos, curPt, 0, true) >= 0;
                }
                if(!curHasTarget)
                {
                        int bestWeapon = -1;
                        float bestDistSq = 0.0f;
                        for(int w = 0; w < NUM_WEAPONS_TRIGGER - 1; w++)
                        {
                                if(!m_TriggerBotWeapons[w].m_Enabled || !m_TriggerBotWeapons[w].m_AutoSwitchWeapon)
                                        continue;
                                // switch target while we are frozen.
                                if(m_TriggerBotWeapons[w].m_OffWhileFreeze && (WeFrozen || (m_TriggerBotWeapons[w].m_FngFreeze && weapon == WEAPON_NINJA)))
                                        continue;
                                vec2 pt;
                                const int t = FindTarget(m_TriggerBotWeapons[w], w, LocalId, MyPos, AimDir, AimPos, pt);
                                if(t < 0)
                                        continue;
                                // v1.56.291: entity (block) targets have no client id — use the aim point.
                                const float distSq = m_FoundEntityTarget ? length_squared(pt - MyPos) : length_squared(pGame->m_aClients[t].m_RenderPos - MyPos);
                                if(bestWeapon < 0 || distSq < bestDistSq)
                                {
                                        bestWeapon = w;
                                        bestDistSq = distSq;
                                }
                        }
                        if(bestWeapon >= 0)
                                pGame->m_Controls.m_aInputData[g_Config.m_ClDummy].m_WantedWeapon = bestWeapon + 1;
                }
        }

        // v1.56.292: Fire channel — the held weapon (0..5). The Trigger fire/hook
        // dropdown is gone: weapons 0..5 always fire, the Hook entry always hooks.
        // Release stale channels first (weapon switch/disable/OffWhileFreeze),
        // otherwise a previous weapon's held fire could clobber the new press.
        for(int w = 0; w < NUM_WEAPONS_TRIGGER - 1; w++)
        {
                const SWeaponSettings &s = m_TriggerBotWeapons[w];
                const bool Paused = s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && weapon == WEAPON_NINJA));
                STriggerChannelState &State = m_aTriggerBotFireStates[w];
                if(w != weapon || !s.m_Enabled || Paused)
                        StopTriggerChannel(State, Input, false, Input.m_Fire);
        }
        for(int EntityMode = 0; EntityMode <= NUM_HOOK_ENTITIES; EntityMode++)
        {
                const SWeaponSettings &s = TriggerBotHookSettings(EntityMode);
                const bool Paused = s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && weapon == WEAPON_NINJA));
                STriggerChannelState &State = m_TriggerBotHookStates[EntityMode];
                if(!s.m_Enabled || Paused)
                        StopTriggerChannel(State, Input, true, Input.m_Fire);
        }
        if(weapon >= 0 && weapon < NUM_WEAPONS_TRIGGER - 1)
        {
                const SWeaponSettings &s = m_TriggerBotWeapons[weapon];
                const bool Paused = s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && weapon == WEAPON_NINJA));
                if(s.m_Enabled && !Paused)
                        UpdateTriggerBotChannel(s, weapon, false, LocalId, MyPos, AimDir, AimPos, weapon, WeFrozen, 0, m_aTriggerBotFireStates[weapon]);
        }

        // Hook channels (weapon index 6) — the hook is always available, so they
        // run independently of the held weapon. v1.56.294: every ENABLED hook
        // block is its own channel (0 = Tee/players, 1..5 = the per-entity
        // blocks); all of them run in the same tick with independent state.
        // The shared m_Hook bit is aggregated: any holding channel wins over a
        // release from another channel.
        const int HookBase = Input.m_Hook;
        bool HookHold = false;
        bool HookRelease = false;
        for(int EntityMode = 0; EntityMode <= NUM_HOOK_ENTITIES; EntityMode++)
        {
                const SWeaponSettings &s = TriggerBotHookSettings(EntityMode);
                const bool Paused = s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && weapon == WEAPON_NINJA));
                if(!s.m_Enabled || Paused)
                        continue;
                STriggerChannelState &State = m_TriggerBotHookStates[EntityMode];
                const bool WasHeld = State.m_InputHeld;
                const bool WasActive = State.m_WasActive;
                UpdateTriggerBotChannel(s, 6, true, LocalId, MyPos, AimDir, AimPos, weapon, WeFrozen, EntityMode, State);
                if(State.m_InputHeld)
                        HookHold = true;
                else if(WasHeld || WasActive)
                        HookRelease = true;
        }
        if(HookHold)
                Input.m_Hook = 1;
        else if(HookRelease)
                Input.m_Hook = 0;
        else
                Input.m_Hook = HookBase;
}

// v1.56.292: one TriggerBot channel (the old per-weapon trigger logic). The
// Fire channel (held weapon 0..5) and the Hook channel (Hook weapon entry,
// index 6) each keep their own State so both can run in the same tick without
// interfering (edge detection, one_tick release tick, random latency).
void CAimBot::UpdateTriggerBotChannel(const SWeaponSettings &s, int Weapon, bool HookChannel, int LocalId, const vec2 &MyPos, vec2 AimDir, vec2 AimPos, int HeldWeapon, bool WeFrozen, int EntityMode, STriggerChannelState &State)
{
        CGameClient *pGame = GameClient();
        CNetObj_PlayerInput &Input = pGame->m_Controls.m_aInputData[g_Config.m_ClDummy];
        // is paused while we are frozen (ninja counts as frozen when this
        // weapon's FNG Freeze is on). Release anything this channel held.
        if(s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && HeldWeapon == WEAPON_NINJA)))
        {
                StopTriggerChannel(State, Input, HookChannel, Input.m_Fire);
                return;
        }
        // v1.56.279: Use silent channel AB — while the AimBot's silent aim is
        // in action, the zone follows the SILENT direction instead of the
        // player's crosshair (Show FOV/Radius draw it too).
        if(s.m_UseSilentChannelAB && pGame->m_Controls.m_SilentAimActive && length(pGame->m_Controls.m_SilentAimOffset) > 0.001f)
        {
                AimPos = pGame->m_Controls.m_SilentAimOffset;
                AimDir = normalize(AimPos);
        }
        vec2 aimPtTb; int target = FindTarget(s, Weapon, LocalId, MyPos, AimDir, AimPos, aimPtTb, EntityMode, !HookChannel);
        bool targetInZone = (target >= 0);

        // v1.56.296: fire-tick aim — the AimBot's Edge/Trigger hook channels trigger
        // on the hook edge read BEFORE this channel presses the hook, so an auto-hook
        // used to leave with the previous, uncorrected aim: the bot's correction only
        // landed a tick AFTER launch, when the hook direction is already fixed
        // (m_HookDir) — the auto-hook always missed tiles. When we are about to press,
        // aim at the target we are firing at FIRST, through the AimBot's Hook block of
        // this entity (silent channel / mode per that block), so the same input that
        // carries m_Hook=1 carries the corrected aim. The "already on an enabled
        // entity" guard still wins, and a block paused while frozen aims nothing.
        bool AimOnFire = false;
        if(HookChannel && targetInZone)
        {
                const SWeaponSettings &AbSettings = AimBotHookSettings(EntityMode);
                if(AbSettings.m_Enabled && !(AbSettings.m_OffWhileFreeze && (WeFrozen || (AbSettings.m_FngFreeze && HeldWeapon == WEAPON_NINJA))) &&
                        !HookAimAlreadyOnEntity(MyPos, AimDir))
                        AimOnFire = true;
        }

        CNetObj_PlayerInput *pInput = &Input;
        int curTick = Client()->GameTick(g_Config.m_ClDummy);

        // one_tick: release the trigger on the tick AFTER it was pressed (exactly 1 tick hold).
        // Done BEFORE the targetInZone check so it runs regardless of current target state.
        if(State.m_ReleaseTick >= 0 && curTick >= State.m_ReleaseTick)
        {
                ReleaseTriggerChannelInput(State, Input, HookChannel, Input.m_Fire);
                State.m_ReleaseTick = -1;
        }

        // Manual hook release (Tee channel, every TriggerMode): the user let go
        // of +hook, so stop driving the hook for this target.
        if(HookChannel && EntityMode == 0 &&
                UpdateManualHookRelease(State, target, m_aManualHookReleases[g_Config.m_ClDummy]))
        {
                Input.m_Hook = 0;
                State.m_InputHeld = false;
                State.m_ReleaseTick = -1;
                State.m_LatencyPending = false;
                State.m_LatencyCounter = 0;
                return;
        }

        int TeeHookAction = -1;
        if(HookChannel && EntityMode == 0 && (s.m_TriggerMode == 1 || s.m_TriggerMode == 2))
        {
                CCharacter *pLocal = pGame->m_PredictedWorld.GetCharacterById(LocalId);
                if(pLocal)
                        TeeHookAction = UpdateTeeHookHold(State, *pLocal->Core(), target, curTick, s.m_TriggerMode);
                if(TeeHookAction == 0)
                {
                        pInput->m_Hook = 0;
                        State.m_InputHeld = false;
                        State.m_ReleaseTick = -1;
                        if(!targetInZone)
                        {
                                State.m_WasActive = false;
                                State.m_LatencyPending = false;
                                State.m_LatencyCounter = 0;
                        }
                        return;
                }
        }

        // Sample latency once on zone entry. A zero countdown means the sampled
        // delay has elapsed; do not sample a new delay every tick. Keep the
        // one_tick edge inactive until the delayed press actually happens.
        if(targetInZone && s.m_RandomLatencyMax > 0)
        {
                if(!State.m_WasActive && !State.m_LatencyPending)
                {
                        const int MinLatency = std::clamp(s.m_RandomLatencyMin, 0, s.m_RandomLatencyMax);
                        State.m_LatencyCounter = MinLatency + (rand() % (s.m_RandomLatencyMax - MinLatency + 1));
                        State.m_LatencyPending = State.m_LatencyCounter > 0;
                        if(State.m_LatencyPending)
                                return;
                }
                else if(State.m_LatencyPending)
                {
                        if(State.m_LatencyCounter > 0)
                                --State.m_LatencyCounter;
                        if(State.m_LatencyCounter > 0)
                                return;
                        State.m_LatencyPending = false;
                }
        }
        else if(!targetInZone || s.m_RandomLatencyMax <= 0)
        {
                State.m_LatencyCounter = 0;
                State.m_LatencyPending = false;
        }

        if(targetInZone)
        {
                // TriggerMode:
                // 0=one_tick   — press trigger for exactly 1 tick (only on edge: target just entered zone),
                //                then release on the next tick. Don't press again until target leaves and re-enters.
                // 1=hold       — hold trigger while target in zone, release when it leaves (good for guns)
                // 2=hold_always — keep holding trigger even after the target leaves the zone
                // 3=every_tick — press trigger every tick (spam edge) while target in zone (good for hammer)
                if(s.m_TriggerMode == 0) // one_tick
                {
                        if(!State.m_WasActive) // edge: target just entered zone
                        {
                                if(!HookChannel)
                                {
                                        FireWeapon();
                                        State.m_InputHeld = true;
                                }
                                else
                                {
                                        if(AimOnFire)
                                                ApplyAim(target, MyPos, AimBotHookSettings(EntityMode), aimPtTb);
                                        DoHook();
                                        State.m_InputHeld = true;
                                }
                                State.m_ReleaseTick = curTick + 1; // release on next tick
                        }
                }
                else if(s.m_TriggerMode == 1 || s.m_TriggerMode == 2) // hold / hold_always
                {
                        if(!HookChannel)
                        {
                                Input.m_Fire = KxTbFireHold(Input.m_Fire);
                                State.m_InputHeld = true;
                        }
                        else
                        {
                                // Keep checking the zone while held so the trigger
                                // can be released on exit, but aim only on entry.
                                // Re-aiming on every held tick makes the hook track
                                // the tee continuously instead of making one shot.
                                if(TeeHookAction == 2)
                                        ApplyAim(target, MyPos, s, aimPtTb);
                                else if(TeeHookAction < 0 && !State.m_WasActive && AimOnFire)
                                        ApplyAim(target, MyPos, AimBotHookSettings(EntityMode), aimPtTb);
                                Input.m_Hook = 1;
                                State.m_InputHeld = true;
                        }
                }
                else // every_tick (3) — spam: force a new edge every tick
                {
                        if(!HookChannel)
                        {
                                Input.m_Fire = KxTbFirePress(Input.m_Fire); // increment + set bit = new edge
                                State.m_InputHeld = true;
                        }
                        else if(!State.m_InputHeld)
                        {
                                if(AimOnFire)
                                        ApplyAim(target, MyPos, AimBotHookSettings(EntityMode), aimPtTb);
                                Input.m_Hook = 1;
                                State.m_InputHeld = true;
                        }
                        else
                        {
                                Input.m_Hook = 0; // toggle for hook edge spam
                                State.m_InputHeld = false;
                        }
                }
                State.m_WasActive = true;
        }
        else
        {
                // Target left zone — release for hold/every_tick modes.
                // one_tick releases via m_ReleaseTick; hold_always stays held.
                if(s.m_TriggerMode == 1 || s.m_TriggerMode == 3)
                {
                        // Only release what this channel actually drove (don't
                        // clobber the player's own input).
                        if(State.m_WasActive || State.m_InputHeld)
                                ReleaseTriggerChannelInput(State, Input, HookChannel, Input.m_Fire);
                }
                else if(s.m_TriggerMode == 2 && State.m_InputHeld)
                {
                        // hold_always keeps the trigger held after target leaves.
                        if(!HookChannel)
                                Input.m_Fire = KxTbFireHold(Input.m_Fire);
                        else
                                Input.m_Hook = 1;
                }
                State.m_WasActive = false;
                State.m_LatencyCounter = 0;
                State.m_LatencyPending = false;
        }
}

void CAimBot::RenderFov(const SWeaponSettings &Settings, const vec2 &MyPos, const vec2 &AimDir, float Alpha, int Weapon, int EntityMode)
{
        float halfFovRad = (Settings.m_Fov * 0.5f) * (pi / 180.0f);
        float myAngle = atan2f(AimDir.y, AimDir.x);
        float radius = Settings.m_Radius;
        int LineSize = KxLineSize(KX_LINE_AIMBOT);
        float HalfWidth = 0.5f + (float)(LineSize > 0 ? LineSize - 1 : 0) * 0.25f;
        bool useRay = Settings.m_UseRaycastShow;

        // Build line segments. Each segment is a pair (p0, p1).
        std::vector<std::pair<vec2, vec2>> segments;
        if(useRay)
        {
                // v1.56.92: Show only 2 edge lines (left + right) with wall collision.
                // The arc (radius circle) is drawn by RenderRadius with N raycast points.
                float leftAngle = myAngle - halfFovRad;
                float rightAngle = myAngle + halfFovRad;
                // v1.56.263: show rays stop on walls AND players (same blocking
                // physics as the targeting raycast) — no more rays drawn through tees.
                const vec2 leftEnd = RayShowEndPoint(MyPos, MyPos + vec2(cosf(leftAngle), sinf(leftAngle)) * radius, Weapon, EntityMode);
                const vec2 rightEnd = RayShowEndPoint(MyPos, MyPos + vec2(cosf(rightAngle), sinf(rightAngle)) * radius, Weapon, EntityMode);
                segments.push_back({MyPos, leftEnd});
                segments.push_back({MyPos, rightEnd});
        }
        else
        {
                segments.push_back({MyPos, MyPos + vec2(cosf(myAngle - halfFovRad), sinf(myAngle - halfFovRad)) * radius});
                segments.push_back({MyPos, MyPos + vec2(cosf(myAngle + halfFovRad), sinf(myAngle + halfFovRad)) * radius});
        }

        // v1.56.104: Layer > 0 → defer to CKinetixLines (renders on top of fg blocks).
        if(g_Config.m_KxLineRenderingLayer > 0)
        {
                float hw = LineSize > 0 ? HalfWidth : 0.0f;
                for(size_t i = 0; i < segments.size(); i++)
                {
                        // v1.56.210: per-segment color when gradient is on.
                        ColorRGBA c = ColorRGBA(KxLineColorAt(KX_LINE_AIMBOT, (int)i), true);
                        c.a = Alpha;
                        KinetixEnqueueLine(segments[i].first, segments[i].second, c, hw);
                }
                return;
        }

        Graphics()->TextureClear();
        if(LineSize > 0)
        {
                Graphics()->QuadsBegin();
                for(size_t i = 0; i < segments.size(); i++)
                {
                        vec2 p0 = segments[i].first;
                        vec2 p1 = segments[i].second;
                        vec2 dir = normalize(p1 - p0);
                        if(length(dir) < 0.001f)
                                continue;
                        vec2 perp = vec2(dir.y, -dir.x) * HalfWidth;
                        IGraphics::CFreeformItem q(
                                p0.x - perp.x, p0.y - perp.y, p0.x + perp.x, p0.y + perp.y,
                                p1.x - perp.x, p1.y - perp.y, p1.x + perp.x, p1.y + perp.y);
                        // v1.56.210: per-segment color when gradient is on.
                        ColorRGBA segCol = ColorRGBA(KxLineColorAt(KX_LINE_AIMBOT, (int)i), true);
                        Graphics()->SetColor(segCol.r, segCol.g, segCol.b, Alpha);
                        Graphics()->QuadsDrawFreeform(&q, 1);
                }
                Graphics()->QuadsEnd();
        }
        else
        {
                Graphics()->LinesBegin();
                for(size_t i = 0; i < segments.size(); i++)
                {
                        // v1.56.210: per-segment color when gradient is on.
                        ColorRGBA segCol = ColorRGBA(KxLineColorAt(KX_LINE_AIMBOT, (int)i), true);
                        Graphics()->SetColor(segCol.r, segCol.g, segCol.b, Alpha);
                        IGraphics::CLineItem Line(segments[i].first.x, segments[i].first.y, segments[i].second.x, segments[i].second.y);
                        Graphics()->LinesDraw(&Line, 1);
                }
                Graphics()->LinesEnd();
        }
}

void CAimBot::RenderRadius(const SWeaponSettings &Settings, const vec2 &MyPos, const vec2 &AimDir, float Alpha, int Weapon, int EntityMode)
{
        float halfFovRad = (Settings.m_Fov * 0.5f) * (pi / 180.0f);
        float myAngle = atan2f(AimDir.y, AimDir.x);
        float radius = Settings.m_Radius;
        int LineSize = KxLineSize(KX_LINE_AIMBOT);
        float HalfWidth = 0.5f + (float)(LineSize > 0 ? LineSize - 1 : 0) * 0.25f;
        bool useRay = Settings.m_UseRaycastShow;
        int segments = useRay ? 64 : 48;

        std::vector<vec2> points;
        for(int i = 0; i <= segments; i++)
        {
                float t = (float)i / (float)segments;
                float a = myAngle - halfFovRad + t * (2.0f * halfFovRad);
                vec2 p = MyPos + vec2(cosf(a), sinf(a)) * radius;
                if(useRay)
                {
                        // v1.56.263: stop arc rays on players too, not just walls.
                        p = RayShowEndPoint(MyPos, p, Weapon, EntityMode);
                }
                points.push_back(p);
        }

        // v1.56.104: Layer > 0 → defer to CKinetixLines (renders on top of fg blocks).
        if(g_Config.m_KxLineRenderingLayer > 0)
        {
                float hw = LineSize > 0 ? HalfWidth : 0.0f;
                for(size_t i = 0; i + 1 < points.size(); i++)
                {
                        // v1.56.210: per-segment color when gradient is on.
                        ColorRGBA c = ColorRGBA(KxLineColorAt(KX_LINE_AIMBOT, (int)i), true);
                        c.a = Alpha;
                        KinetixEnqueueLine(points[i], points[i + 1], c, hw);
                }
                return;
        }

        Graphics()->TextureClear();
        if(LineSize > 0)
        {
                Graphics()->QuadsBegin();
                for(size_t i = 0; i + 1 < points.size(); i++)
                {
                        vec2 p0 = points[i];
                        vec2 p1 = points[i + 1];
                        vec2 dir = normalize(p1 - p0);
                        if(length(dir) < 0.001f)
                                continue;
                        vec2 perp = vec2(dir.y, -dir.x) * HalfWidth;
                        IGraphics::CFreeformItem q(
                                p0.x - perp.x, p0.y - perp.y, p0.x + perp.x, p0.y + perp.y,
                                p1.x - perp.x, p1.y - perp.y, p1.x + perp.x, p1.y + perp.y);
                        // v1.56.210: per-segment color when gradient is on.
                        ColorRGBA segCol = ColorRGBA(KxLineColorAt(KX_LINE_AIMBOT, (int)i), true);
                        Graphics()->SetColor(segCol.r, segCol.g, segCol.b, Alpha);
                        Graphics()->QuadsDrawFreeform(&q, 1);
                }
                Graphics()->QuadsEnd();
        }
        else
        {
                Graphics()->LinesBegin();
                for(size_t i = 0; i + 1 < points.size(); i++)
                {
                        // v1.56.210: per-segment color when gradient is on.
                        ColorRGBA segCol = ColorRGBA(KxLineColorAt(KX_LINE_AIMBOT, (int)i), true);
                        Graphics()->SetColor(segCol.r, segCol.g, segCol.b, Alpha);
                        IGraphics::CLineItem Line(points[i].x, points[i].y, points[i + 1].x, points[i + 1].y);
                        Graphics()->LinesDraw(&Line, 1);
                }
                Graphics()->LinesEnd();
        }
}

// v1.56.196: ComputePredictedAimPoint removed. Real predict now lives inline
// in FindTarget — one CopyWorld + pre-roll of MAX_PREDICT_TICKS ticks builds a
// positions[MAX_CLIENTS][MAX_PREDICT_TICKS+1] table, then linear tick-scan with
// sub-tick interpolation (linear interp of flightTime between adjacent ticks).

// v6.18: TAS playground adapters. The sandbox world is the single source of
// truth: targets, blocking, freeze and teams come from it, prediction copies
// it, and every aim/fire/hook edit lands on the local tick input (and on the
// sandbox crosshair when the weapon is not Silent). The network silent channel
// and the real client's bot state are never touched.
void CAimBot::ResetPlayground()
{
	m_PlaygroundPrediction.m_Valid = false;
	for(auto &State : m_aPgTriggerFireStates)
		State = STriggerChannelState{};
	for(auto &State : m_PgTriggerHookStates)
		State = STriggerChannelState{};
	m_PgTriggerLastTick = -1;
	m_PgManualHookReleases = 0;
	m_PgSmoothPos = vec2(0, 0);
	m_PgSmoothInit = false;
	m_PgSilentSmoothPos = vec2(0, 0);
	m_PgSilentSmoothInit = false;
	m_PgPrevHook = false;
	for(auto &State : m_aPgHookJitter)
		State = SHookJitterState{};
	m_PgSilentActive = false;
	m_PgSilentOffset = vec2(0, 0);
	m_PgLastTick = -1;
}

bool CAimBot::PgPassesFilters(CGameWorld &World, int ClientId, int LocalId, const SWeaponSettings &Settings) const
{
	const CCharacter *pChar = World.GetCharacterById(ClientId);
	if(!pChar)
		return false;
	const int MyTeam = World.Teams()->Team(LocalId);
	const int Team = World.Teams()->Team(ClientId);
	if(Settings.m_TeamFilter == 1 && Team != MyTeam)
		return false;
	if(Settings.m_TeamFilter == 2 && Team == MyTeam)
		return false;
	if(Settings.m_TeamFilter == 3 && Team != TEAM_BLUE)
		return false;
	if(Settings.m_TeamFilter == 4 && Team != TEAM_RED)
		return false;
	// Dummy filter: the sandbox dummy pool is the local equivalent of the
	// network local ids. Spawned tees are not dummies.
	bool IsDummy = false;
	const CTas &Tas = GameClient()->m_Tas;
	for(int D = 1; D < Tas.PgDummyLimit(); ++D)
	{
		if(Tas.PlaygroundCharacter(D) == World.GetCharacterById(ClientId))
		{
			IsDummy = true;
			break;
		}
	}
	if(Settings.m_DummyFilter == 1 && IsDummy)
		return false;
	if(Settings.m_DummyFilter == 2 && !IsDummy)
		return false;
	if(Settings.m_TargetsFilter != 0)
	{
		bool Found = false;
		bool AnyValid = false;
		const char *pIds = Settings.m_aTargetsFilter;
		while(*pIds)
		{
			while(*pIds && (*pIds == ' ' || *pIds == ',' || *pIds == ';'))
				pIds++;
			if(!*pIds)
				break;
			if(*pIds >= '0' && *pIds <= '9')
			{
				const int Id = atoi(pIds);
				if(Id >= 0 && Id < MAX_CLIENTS && World.GetCharacterById(Id))
				{
					AnyValid = true;
					if(Id == ClientId)
						Found = true;
				}
			}
			while(*pIds && *pIds != ' ' && *pIds != ',' && *pIds != ';')
				pIds++;
		}
		if(Settings.m_TargetsFilter == 1 && AnyValid && !Found)
			return false;
		if(Settings.m_TargetsFilter == 2 && AnyValid && Found)
			return false;
	}
	bool IsFrozen = pChar->m_FreezeTime > 0 || pChar->Core()->m_DeepFrozen;
	if(Settings.m_FngFreeze && pChar->GetActiveWeapon() == WEAPON_NINJA)
		IsFrozen = true;
	if(Settings.m_FreezeFilter == 1 && !IsFrozen)
		return false;
	if(Settings.m_FreezeFilter == 2 && IsFrozen)
		return false;
	return true;
}

bool CAimBot::PgHookAimOnEntity(CGameWorld &World, int LocalId, const vec2 &MyPos, const vec2 &AimDir)
{
	CCollision *pCol = World.Collision();
	if(!pCol)
		return false;
	const vec2 PlayerRayEnd = MyPos + AimDir * GetWeaponRadius(6);
	vec2 PlayerHitPos;
        const bool PlayerHit = TraceHookCached(pCol, MyPos, PlayerRayEnd, &PlayerHitPos);
	const vec2 Stop = PlayerHit ? PlayerHitPos : PlayerRayEnd;
	if(AimBotHookSettings(0).m_Enabled)
	{
		const vec2 Seg = Stop - MyPos;
		const float SegLenSq = length_squared(Seg);
		const float GrabR = CCharacterCore::PhysicalSize() + 2.0f;
		const float GrabSq = GrabR * GrabR;
		for(int i = 0; i < MAX_CLIENTS; i++)
		{
			if(i == LocalId)
				continue;
			CCharacter *pChar = World.GetCharacterById(i);
			if(!pChar || !pChar->CanCollide(LocalId))
				continue;
			const vec2 Pos = pChar->Core()->m_Pos;
			float t = 0.0f;
			if(SegLenSq > 0.0001f)
				t = std::clamp(dot(Pos - MyPos, Seg) / SegLenSq, 0.0f, 1.0f);
			if(length_squared((MyPos + Seg * t) - Pos) < GrabSq)
				return true;
		}
	}
	vec2 HitPos;
	int HitTile = 0;
        const bool Hit = TraceHookCached(pCol, MyPos, MyPos + AimDir * HOOK_TILE_REACH, &HitPos, &HitTile);
	if(!Hit)
		return false;
	const int Mode = KxEntityModeFromTile(HitTile);
	return Mode == 1 && AimBotHookSettings(Mode).m_Enabled;
}

int CAimBot::PgFindTarget(CGameWorld &World, const SWeaponSettings &Settings, int Weapon, int LocalId, const vec2 &MyPos, const vec2 &AimDir, const vec2 &AimPos, vec2 &outAimPoint, int EntityMode, bool AnyOnly, SHookJitterState *pHookJitter)
{
	m_FoundEntityTarget = false;
	if(EntityMode != 0)
		return FindEntityTarget(Settings, MyPos, AimDir, AimPos, outAimPoint, EntityMode, World.Collision());
	const float MyAngle = atan2f(AimDir.y, AimDir.x);
	const float HalfFovRad = (Settings.m_Fov * 0.5f) * (pi / 180.0f);
	constexpr float HB_HITBOX = CCharacterCore::PhysicalSize();

	// Real Predict against the sandbox world: same pre-roll as the network
	// FindTarget, but every tee is fed its own local input.
	const auto &PredPositions = m_PlaygroundPrediction.m_aPositions;
	const auto &PredValid = m_PlaygroundPrediction.m_aValid;
	float ProjSpeed = 0.0f;
	float ProjCurvature = 0.0f;
	bool ProjSpeedPerTick = false;
	const float HookLaunchOffset = Weapon == 6 ? CCharacterCore::PhysicalSize() * 1.5f : 0.0f;
	bool PredictActive = false;
		CCharacter *pLocalChar = World.GetCharacterById(LocalId);
		const int TuneZoneIndex = pLocalChar ? pLocalChar->GetOverriddenTuneZone() : 0;
		const CTuningParams *pT = World.TuningList() && TuneZoneIndex >= 0 && TuneZoneIndex < TuneZone::NUM ?
			World.GetTuning(TuneZoneIndex) : nullptr;
		if(pT)
		switch(Weapon)
		{
		case WEAPON_GUN: ProjSpeed = pT->m_GunSpeed; ProjSpeedPerTick = false; break;
		case WEAPON_GRENADE:
			ProjSpeed = pT->m_GrenadeSpeed;
			ProjCurvature = pT->m_GrenadeCurvature;
			ProjSpeedPerTick = false;
			break;
		case 6: ProjSpeed = pT->m_HookFireSpeed; ProjSpeedPerTick = true; break;
		default: break;
		}
		if(ProjSpeed > 1.0f)
			PredictActive = true;
	if(PredictActive)
		PredictActive = PreparePrediction(World, LocalId, m_PlaygroundPrediction, true);
	const auto PredJitAim = [&](int TargetIdx, const vec2 &SeedCenter, const vec2 &JOff) -> vec2 {
		if(Weapon == WEAPON_GRENADE)
		{
			vec2 ImpactPoint, AimVector;
			float FlightTicks;
			if(KxPredictGrenadeIntercept(PredPositions[TargetIdx], MAX_PREDICT_TICKS, MyPos,
				   ProjSpeed, ProjCurvature, JOff, ImpactPoint, AimVector, FlightTicks))
				return MyPos + AimVector;
			return SeedCenter + JOff;
		}
		vec2 Cand = SeedCenter + JOff;
		for(int Iter = 0; Iter < 8; Iter++)
		{
			float T = std::max(0.0f, length(Cand - MyPos) - HookLaunchOffset);
			T = ProjSpeedPerTick ? T / ProjSpeed : T * (float)SERVER_TICK_SPEED / ProjSpeed;
			T = std::clamp(T, 0.0f, (float)MAX_PREDICT_TICKS);
			const int t = (int)T;
			const int tNext = (t < MAX_PREDICT_TICKS) ? t + 1 : t;
			const vec2 NewCand = mix(PredPositions[TargetIdx][t], PredPositions[TargetIdx][tNext], T - (float)t) + JOff;
			if(length(NewCand - Cand) < 0.05f)
				return NewCand;
			Cand = NewCand;
		}
		return Cand;
	};

	int BestTarget = -1;
	float BestScore = 1e18f;
	float BestScoreDistanceSq = 1e18f;
	vec2 BestAimPoint = vec2(0, 0);
	vec2 BlockerPositions[MAX_CLIENTS];
	bool BlockerValid[MAX_CLIENTS] = {};
	bool BlockerCollides[MAX_CLIENTS] = {};
	CCharacter *pLocal = World.GetCharacterById(LocalId);
	for(int i = 0; i < MAX_CLIENTS; ++i)
	{
		if(i == LocalId)
			continue;
		if(CCharacter *pBlocker = World.GetCharacterById(i))
		{
			BlockerPositions[i] = pBlocker->Core()->m_Pos;
			BlockerValid[i] = true;
                        BlockerCollides[i] = pLocal && !KxSoloDisablesProjectileHit(World, Weapon) &&
                                pBlocker->CanCollide(LocalId);
		}
	}
	const auto BlockedByCharacter = [&](int TargetId, const vec2 &From, const vec2 &To) {
		const float BlockRSq = CCharacterCore::PhysicalSize() * CCharacterCore::PhysicalSize();
		const vec2 Dir = To - From;
		const float LenSq = length_squared(Dir);
		if(LenSq < 0.0001f)
			return false;
		for(int i = 0; i < MAX_CLIENTS; ++i)
		{
			if(i == TargetId || !BlockerValid[i] || !BlockerCollides[i])
				continue;
			const float t = std::clamp(dot(BlockerPositions[i] - From, Dir) / LenSq, 0.0f, 1.0f);
			if(length_squared(From + Dir * t - BlockerPositions[i]) < BlockRSq)
				return true;
		}
		return false;
	};
	for(int i = 0; i < MAX_CLIENTS; i++)
	{
		if(i == LocalId || !PgPassesFilters(World, i, LocalId, Settings))
			continue;
		CCharacter *pTargetChar = World.GetCharacterById(i);
		if(!pTargetChar)
			continue;
		vec2 TargetCenter = pTargetChar->Core()->m_Pos;
		if(PredictActive && PredValid[i] && Weapon == WEAPON_GRENADE)
		{
			vec2 PredictedPos, AimVector;
			float FlightTicks;
			if(!KxPredictGrenadeIntercept(PredPositions[i], MAX_PREDICT_TICKS, MyPos,
				   ProjSpeed, ProjCurvature, vec2(0, 0), PredictedPos, AimVector, FlightTicks))
				continue;
			TargetCenter = PredictedPos;
		}
		else if(PredictActive && PredValid[i])
		{
			vec2 PredictedPos = PredPositions[i][0];
			bool Found = false;
			float PrevFlightTime = -1.0f;
			for(int t = 0; t <= MAX_PREDICT_TICKS; t++)
			{
				const float Dist = std::max(0.0f, length(PredPositions[i][t] - MyPos) - HookLaunchOffset);
				if(Dist < 1.0f)
				{
					PredictedPos = PredPositions[i][t];
					Found = true;
					break;
				}
				const float FlightTime = ProjSpeedPerTick ? Dist / ProjSpeed :
					Dist * (float)SERVER_TICK_SPEED / ProjSpeed;
				if(FlightTime <= (float)t)
				{
					if(t == 0 || PrevFlightTime < 0.0f)
						PredictedPos = PredPositions[i][t];
					else
					{
						const float Denominator = 1.0f - (FlightTime - PrevFlightTime);
						const float u = std::clamp(Denominator > 0.001f ?
							(PrevFlightTime - (float)(t - 1)) / Denominator : 0.5f, 0.0f, 1.0f);
						PredictedPos = mix(PredPositions[i][t - 1], PredPositions[i][t], u);
					}
					Found = true;
					break;
				}
				PrevFlightTime = FlightTime;
			}
			if(!Found)
				PredictedPos = PredPositions[i][MAX_PREDICT_TICKS];
			TargetCenter = PredictedPos;
		}
		const float hbR = HB_HITBOX - 1.0f;
		if(!KxAngularTargetPossible(MyPos, AimDir, TargetCenter, hbR, Settings.m_Priority, BestScore))
			continue;
		const float hbDistToMe = distance(MyPos, TargetCenter);
		const float hbToMeAngle = atan2f(MyPos.y - TargetCenter.y, MyPos.x - TargetCenter.x);
		float hbArc = pi;
		if(hbDistToMe > hbR)
			hbArc = acosf(hbR / hbDistToMe);
		constexpr int HB_MAX_SAMPLES = 24;
		const int hbSamples = Weapon == WEAPON_GRENADE ? 1 : HB_MAX_SAMPLES;
		vec2 hbPoints[HB_MAX_SAMPLES];
		if(Weapon == WEAPON_GRENADE)
			hbPoints[0] = TargetCenter;
		else for(int k = 0; k < hbSamples; k++)
		{
			const float a = hbToMeAngle - hbArc + ((k + 0.5f) * 2.0f * hbArc) / (float)hbSamples;
			hbPoints[k] = TargetCenter + vec2(cosf(a), sinf(a)) * hbR;
		}
		float BestSampleScore = 1e18f;
		float BestSampleDistanceSq = 1e18f;
		bool AnyPass = false;
		vec2 SampleAimPoint = TargetCenter;
		if(Weapon != WEAPON_GRENADE)
		{
			vec2 DirectPoint;
			if(KxFindAimRayHitPoint(MyPos, AimDir, TargetCenter, HB_HITBOX - 1.0f, Settings.m_Radius, DirectPoint) &&
				!BlockedByCharacter(i, MyPos, DirectPoint) && !TraceHookCached(World.Collision(), MyPos, DirectPoint))
			{
			float DirectScore;
			if(Settings.m_Priority == 0)
				DirectScore = 0.0f;
			else if(Settings.m_Priority == 1)
				DirectScore = length_squared((DirectPoint - MyPos) - AimPos);
			else
				DirectScore = length_squared(DirectPoint - MyPos);
			const float DirectDistanceSq = length_squared(DirectPoint - MyPos);
			if(KxAimScoreIsBetter(Settings.m_Priority, DirectScore, DirectDistanceSq, BestSampleScore, BestSampleDistanceSq))
			{
				BestSampleScore = DirectScore;
				BestSampleDistanceSq = DirectDistanceSq;
				AnyPass = true;
					SampleAimPoint = Settings.m_UseAngle ? DirectPoint : TargetCenter;
				}
				if(AnyPass && AnyOnly)
				{
					outAimPoint = SampleAimPoint;
					return i;
				}
			}
		}
		const bool DirectIsBestAngle = AnyPass && Settings.m_Priority == 0 && Weapon != WEAPON_GRENADE;
		for(int s = 0; s < hbSamples && !DirectIsBestAngle; s++)
		{
			const vec2 sp = hbPoints[s];
			vec2 ToSample = sp - MyPos;
			const float Dist = length(ToSample);
			if(Dist > Settings.m_Radius || Dist < 1.0f)
				continue;
			vec2 AimPoint = sp;
			vec2 VisiblePoint = sp;
			if(Weapon == WEAPON_GRENADE && PredictActive && PredValid[i])
			{
				vec2 ImpactPoint, AimVector;
				float FlightTicks;
				if(!KxPredictGrenadeIntercept(PredPositions[i], MAX_PREDICT_TICKS, MyPos,
					   ProjSpeed, ProjCurvature, sp - TargetCenter, ImpactPoint, AimVector, FlightTicks))
					continue;
				if(!KxGrenadePathVisible(World.Collision(), MyPos, AimVector,
					   ProjSpeed, ProjCurvature, FlightTicks))
					continue;
				AimPoint = MyPos + AimVector;
				VisiblePoint = ImpactPoint;
				ToSample = AimVector;
			}
			const vec2 Dir = normalize(ToSample);
			const float AngleDiff = atan2f(fabsf(AimDir.x * Dir.y - AimDir.y * Dir.x), dot(AimDir, Dir));
			if(AngleDiff > HalfFovRad)
				continue;
			float Score;
			if(Settings.m_Priority == 0)
				Score = AngleDiff;
			else if(Settings.m_Priority == 1)
					Score = length_squared((sp - MyPos) - AimPos);
			else
				Score = Dist * Dist;
			const float SampleDistanceSq = length_squared(ToSample);
			if(!KxAimScoreIsBetter(Settings.m_Priority, Score, SampleDistanceSq, BestSampleScore, BestSampleDistanceSq) &&
				!(Settings.m_Jitter > 0.0f && Settings.m_UseAngle))
				continue;
			const bool BallisticGrenade = Weapon == WEAPON_GRENADE && PredictActive && PredValid[i];
			const bool Visible = !BlockedByCharacter(i, MyPos, VisiblePoint) &&
				(BallisticGrenade || !TraceHookCached(World.Collision(), MyPos, VisiblePoint));
			if(!Visible)
				continue;
			if(KxAimScoreIsBetter(Settings.m_Priority, Score, SampleDistanceSq, BestSampleScore, BestSampleDistanceSq))
			{
				BestSampleScore = Score;
				BestSampleDistanceSq = SampleDistanceSq;
				AnyPass = true;
				SampleAimPoint = Weapon == WEAPON_GRENADE ? AimPoint : TargetCenter;
			}
		}
		vec2 EdgeAimPoint;
		const auto TraceCandidate = [this](const CCollision *pCol, const vec2 &From, const vec2 &To) {
			return TraceHookCached(pCol, From, To);
		};
		if(!AnyPass && KxFindEdgeScannerPoint(World.Collision(), MyPos, TargetCenter, Settings.m_Radius, TraceCandidate, EdgeAimPoint))
		{
			const vec2 ToEdge = EdgeAimPoint - MyPos;
			const float EdgeDist = length(ToEdge);
			const float EdgeAngle = atan2f(ToEdge.y, ToEdge.x);
			const float EdgeAngleDiff = fabsf(atan2f(sinf(MyAngle - EdgeAngle), cosf(MyAngle - EdgeAngle)));
			if(EdgeDist <= Settings.m_Radius && EdgeAngleDiff <= HalfFovRad &&
				!BlockedByCharacter(i, MyPos, EdgeAimPoint))
			{
				float EdgeScore;
				if(Settings.m_Priority == 0)
					EdgeScore = EdgeAngleDiff;
				else if(Settings.m_Priority == 1)
					EdgeScore = length_squared((EdgeAimPoint - MyPos) - AimPos);
				else
					EdgeScore = EdgeDist * EdgeDist;
				const float EdgeDistanceSq = length_squared(ToEdge);
				if(KxAimScoreIsBetter(Settings.m_Priority, EdgeScore, EdgeDistanceSq, BestSampleScore, BestSampleDistanceSq))
				{
					BestSampleScore = EdgeScore;
					BestSampleDistanceSq = EdgeDistanceSq;
					AnyPass = true;
					SampleAimPoint = EdgeAimPoint;
				}
			}
		}
		if(AnyOnly && AnyPass)
		{
			outAimPoint = SampleAimPoint;
			return i;
		}
		if(!AnyPass || !KxAimScoreIsBetter(Settings.m_Priority, BestSampleScore, BestSampleDistanceSq, BestScore, BestScoreDistanceSq))
			continue;
		BestScore = BestSampleScore;
		BestScoreDistanceSq = BestSampleDistanceSq;
		BestTarget = i;
		BestAimPoint = SampleAimPoint;
		if(Settings.m_Jitter > 0.0f && Weapon == 6 && pHookJitter)
		{
			const float JitScale = Settings.m_Jitter / 100.0f;
			vec2 JOff;
			if(pHookJitter->m_Valid && pHookJitter->m_TargetId == i &&
				fabsf(pHookJitter->m_JitterScale - JitScale) < 0.001f &&
				!pHookJitter->m_UseAngle)
				JOff = pHookJitter->m_Offset;
			else
			{
				const float JAng = ((float)rand() / (float)RAND_MAX) * pi * 2.0f;
				const float JMag = ((float)rand() / (float)RAND_MAX) * hbR * JitScale;
				JOff = vec2(cosf(JAng), sinf(JAng)) * JMag;
				pHookJitter->m_Valid = true;
				pHookJitter->m_TargetId = i;
				pHookJitter->m_Offset = JOff;
				pHookJitter->m_JitterScale = JitScale;
				pHookJitter->m_UseAngle = false;
			}
			const vec2 BaseAim = BestAimPoint;
			const vec2 Cand = PredictActive && PredValid[i] ?
				PredJitAim(i, TargetCenter, JOff) : TargetCenter + JOff;
			const bool Visible = !TraceHookCached(World.Collision(), MyPos, Cand) &&
				!BlockedByCharacter(i, MyPos, Cand);
			BestAimPoint = Visible ? Cand : BaseAim;
		}
		else if(Settings.m_Jitter > 0.0f)
		{
			const float JitScale = Settings.m_Jitter / 100.0f;
			const vec2 BaseAim = BestAimPoint;
			for(int Attempt = 0; Attempt < 4; Attempt++)
			{
				const float JAng = ((float)rand() / (float)RAND_MAX) * pi * 2.0f;
				const float JMag = ((float)rand() / (float)RAND_MAX) * hbR * JitScale;
				const vec2 JOff = vec2(cosf(JAng), sinf(JAng)) * JMag;
				vec2 Cand = BaseAim + JOff;
				if(PredictActive && PredValid[i])
					Cand = PredJitAim(i, TargetCenter, JOff);
				const bool Visible = Weapon == WEAPON_GRENADE && PredictActive && PredValid[i] ?
					KxGrenadePathVisible(World.Collision(), MyPos, Cand - MyPos, ProjSpeed, ProjCurvature,
						std::max(0.0f, length(Cand - MyPos) - CCharacterCore::PhysicalSize() * 0.75f) *
							(float)SERVER_TICK_SPEED / ProjSpeed) :
					!TraceHookCached(World.Collision(), MyPos, Cand);
				if(Visible &&
					!BlockedByCharacter(i, MyPos, Cand))
				{
					BestAimPoint = Cand;
					break;
				}
				if(Attempt == 3)
					BestAimPoint = BaseAim;
			}
		}
	}
	outAimPoint = BestAimPoint;
	return BestTarget;
}

void CAimBot::PgApplyAim(const SWeaponSettings &Settings, const vec2 &MyPos, const vec2 &AimPoint, CNetObj_PlayerInput &Input, vec2 &Mouse, int Tick)
{
	vec2 AimOffset = AimPoint - MyPos;
	const float MaxMouseDistance = GameClient()->m_Controls.GetMaxMouseDistance();
	const float AimDistance = length(AimOffset);
	if(AimDistance > MaxMouseDistance && AimDistance > 0.0f)
		AimOffset *= MaxMouseDistance / AimDistance;
	if(Settings.m_AimMode == 3)
	{
		float Speed = std::max(Settings.m_SmoothSpeed, 0.1f);
		const bool NewTick = (m_PgLastTick != Tick);
		m_PgLastTick = Tick;
		vec2 Cur;
		if(Settings.m_Silent)
		{
			if(!m_PgSilentSmoothInit)
			{
				m_PgSilentSmoothPos = Mouse;
				m_PgSilentSmoothInit = true;
			}
			Cur = m_PgSilentSmoothPos;
		}
		else
		{
			if(!m_PgSmoothInit)
			{
				m_PgSmoothPos = Mouse;
				m_PgSmoothInit = true;
			}
			Cur = m_PgSmoothPos;
		}
		if(NewTick)
		{
			const float Dist = length(AimOffset - Cur);
			if(Dist <= Speed)
				Cur = AimOffset;
			else if(Settings.m_SmoothCenterSnap && length(Cur) > 0.5f && length(AimOffset) > 0.5f)
			{
				const float a0 = atan2f(Cur.y, Cur.x);
				const float a1 = atan2f(AimOffset.y, AimOffset.x);
				float dA = atan2f(sinf(a1 - a0), cosf(a1 - a0));
				const float MaxRot = Speed / std::max(length(Cur), 1.0f);
				dA = std::clamp(dA, -MaxRot, MaxRot);
				float Len = length(Cur);
				Len += std::clamp(length(AimOffset) - Len, -Speed, Speed);
				Cur = vec2(cosf(a0 + dA), sinf(a0 + dA)) * Len;
			}
			else
				Cur = Cur + normalize(AimOffset - Cur) * Speed;
			if(Settings.m_Silent)
				m_PgSilentSmoothPos = Cur;
			else
			{
				m_PgSmoothPos = Cur;
				Mouse = Cur;
			}
		}
		Input.m_TargetX = (int)Cur.x;
		Input.m_TargetY = (int)Cur.y;
		if(Settings.m_Silent)
		{
			m_PgSilentActive = true;
			m_PgSilentOffset = Cur;
		}
		return;
	}
	m_PgSmoothInit = false;
	m_PgSilentSmoothInit = false;
	if(Settings.m_Silent || Settings.m_AimMode == 0)
	{
		// Silent and Edge never move the sandbox crosshair: the correction
		// lives only in this tick's input (Edge is exactly one tick by construction).
		Input.m_TargetX = (int)AimOffset.x;
		Input.m_TargetY = (int)AimOffset.y;
		if(Settings.m_Silent)
		{
			m_PgSilentActive = true;
			m_PgSilentOffset = AimOffset;
		}
		return;
	}
	Mouse = AimOffset;
	Input.m_TargetX = (int)AimOffset.x;
	Input.m_TargetY = (int)AimOffset.y;
}

void CAimBot::PgTriggerChannel(CGameWorld &World, const SWeaponSettings &s, int Weapon, bool HookChannel, int LocalId, const vec2 &MyPos, vec2 AimDir, vec2 AimPos, int HeldWeapon, bool WeFrozen, int EntityMode, STriggerChannelState &State, CNetObj_PlayerInput &Input, vec2 &Mouse)
{
	if(s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && HeldWeapon == WEAPON_NINJA)))
	{
		StopTriggerChannel(State, Input, HookChannel, Input.m_Fire);
		return;
	}
	if(s.m_UseSilentChannelAB && m_PgSilentActive && length(m_PgSilentOffset) > 0.001f)
	{
		AimPos = m_PgSilentOffset;
		AimDir = normalize(AimPos);
	}
	vec2 AimPt;
	const int Target = PgFindTarget(World, s, Weapon, LocalId, MyPos, AimDir, AimPos, AimPt, EntityMode, !HookChannel);
	const bool TargetInZone = Target >= 0;
	bool AimOnFire = false;
	if(HookChannel && TargetInZone)
	{
		const SWeaponSettings &Ab = AimBotHookSettings(EntityMode);
		if(Ab.m_Enabled && !(Ab.m_OffWhileFreeze && (WeFrozen || (Ab.m_FngFreeze && HeldWeapon == WEAPON_NINJA))) &&
			!PgHookAimOnEntity(World, LocalId, MyPos, AimDir))
			AimOnFire = true;
	}
	CCharacter *pLocal = World.GetCharacterById(LocalId);
	const int PrevFire = pLocal ? pLocal->GetLatestInput().m_Fire : Input.m_Fire;
	const int CurTick = World.GameTick();
	if(State.m_ReleaseTick >= 0 && CurTick >= State.m_ReleaseTick)
	{
		if(!HookChannel)
			ReleaseTriggerChannelInput(State, Input, false, PrevFire);
		else
		{
			Input.m_Hook = 0;
			State.m_InputHeld = false;
		}
		State.m_ReleaseTick = -1;
	}
	if(HookChannel && EntityMode == 0 &&
		UpdateManualHookRelease(State, Target, m_PgManualHookReleases))
	{
		Input.m_Hook = 0;
		State.m_InputHeld = false;
		State.m_ReleaseTick = -1;
		State.m_LatencyPending = false;
		State.m_LatencyCounter = 0;
		return;
	}
	int TeeHookAction = -1;
	if(HookChannel && EntityMode == 0 && (s.m_TriggerMode == 1 || s.m_TriggerMode == 2))
	{
		if(pLocal)
			TeeHookAction = UpdateTeeHookHold(State, *pLocal->Core(), Target, CurTick, s.m_TriggerMode);
		if(TeeHookAction == 0)
		{
			Input.m_Hook = 0;
			State.m_InputHeld = false;
			State.m_ReleaseTick = -1;
			if(!TargetInZone)
			{
				State.m_WasActive = false;
				State.m_LatencyPending = false;
				State.m_LatencyCounter = 0;
			}
			return;
		}
	}
	if(TargetInZone && s.m_RandomLatencyMax > 0)
	{
		if(!State.m_WasActive && !State.m_LatencyPending)
		{
			const int MinLatency = std::clamp(s.m_RandomLatencyMin, 0, s.m_RandomLatencyMax);
			State.m_LatencyCounter = MinLatency + rand() % (s.m_RandomLatencyMax - MinLatency + 1);
			State.m_LatencyPending = State.m_LatencyCounter > 0;
			if(State.m_LatencyPending)
				return;
		}
		else if(State.m_LatencyPending)
		{
			if(State.m_LatencyCounter > 0)
				--State.m_LatencyCounter;
			if(State.m_LatencyCounter > 0)
				return;
			State.m_LatencyPending = false;
		}
	}
	else if(!TargetInZone || s.m_RandomLatencyMax <= 0)
	{
		State.m_LatencyCounter = 0;
		State.m_LatencyPending = false;
	}
	if(TargetInZone)
	{
		if(s.m_TriggerMode == 0)
		{
			if(!State.m_WasActive)
			{
				if(!HookChannel)
				{
					Input.m_Fire = KxTbFirePress(PrevFire);
					State.m_InputHeld = true;
				}
				else
				{
					if(AimOnFire)
						PgApplyAim(AimBotHookSettings(EntityMode), MyPos, AimPt, Input, Mouse, CurTick);
					Input.m_Hook = 1;
					State.m_InputHeld = true;
				}
				State.m_ReleaseTick = CurTick + 1;
			}
		}
		else if(s.m_TriggerMode == 1 || s.m_TriggerMode == 2)
		{
			if(!HookChannel)
			{
				Input.m_Fire = KxTbFireHold(PrevFire);
				State.m_InputHeld = true;
			}
			else
			{
				if(TeeHookAction == 2)
					PgApplyAim(s, MyPos, AimPt, Input, Mouse, CurTick);
				else if(TeeHookAction < 0 && !State.m_WasActive && AimOnFire)
					PgApplyAim(AimBotHookSettings(EntityMode), MyPos, AimPt, Input, Mouse, CurTick);
				Input.m_Hook = 1;
				State.m_InputHeld = true;
			}
		}
		else
		{
			if(!HookChannel)
			{
				Input.m_Fire = KxTbFirePress(PrevFire);
				State.m_InputHeld = true;
			}
			else if(!State.m_InputHeld)
			{
				if(AimOnFire)
					PgApplyAim(AimBotHookSettings(EntityMode), MyPos, AimPt, Input, Mouse, CurTick);
				Input.m_Hook = 1;
				State.m_InputHeld = true;
			}
			else
			{
				Input.m_Hook = 0;
				State.m_InputHeld = false;
			}
		}
		State.m_WasActive = true;
	}
	else
	{
		if((s.m_TriggerMode == 1 || s.m_TriggerMode == 3) && (State.m_WasActive || State.m_InputHeld))
		{
			if(!HookChannel)
				ReleaseTriggerChannelInput(State, Input, false, PrevFire);
			else
			{
				Input.m_Hook = 0;
				State.m_InputHeld = false;
				State.m_ReleaseTick = -1;
			}
		}
		else if(s.m_TriggerMode == 2 && State.m_InputHeld)
		{
			if(!HookChannel)
				Input.m_Fire = KxTbFireHold(PrevFire);
			else
				Input.m_Hook = 1;
		}
		State.m_WasActive = false;
		State.m_LatencyCounter = 0;
		State.m_LatencyPending = false;
	}
}

void CAimBot::ApplyPlayground(CGameWorld &World, int LocalId, CNetObj_PlayerInput &Input, vec2 &Mouse)
{
	SyncSavedSettings();
	ResetPredictionCaches();
	m_PgSilentActive = false;
	CCharacter *pChar = World.GetCharacterById(LocalId);
	if(!pChar)
	{
		for(auto &State : m_aPgTriggerFireStates)
			StopTriggerChannel(State, Input, false, Input.m_Fire);
		for(auto &State : m_PgTriggerHookStates)
			StopTriggerChannel(State, Input, true, Input.m_Fire);
		return;
	}
	const int Weapon = pChar->GetActiveWeapon();
	const vec2 MyPos = pChar->Core()->m_Pos;
	vec2 AimPos = Mouse;
	vec2 AimDir = normalize(AimPos);
	if(length(AimDir) < 0.001f)
		AimDir = vec2(1, 0);
	const bool WeFrozen = pChar->m_FreezeTime > 0 || pChar->Core()->m_DeepFrozen;
	const int Tick = World.GameTick();

	if(g_Config.m_KxAimBot)
	{
		// Auto Switch Weapon (held weapon has no target in its zone).
		bool CurHasTarget = false;
		if(Weapon >= 0 && Weapon < NUM_WEAPONS_AIM - 1 && m_AimBotWeapons[Weapon].m_Enabled)
		{
			vec2 CurPt;
			CurHasTarget = PgFindTarget(World, m_AimBotWeapons[Weapon], Weapon, LocalId, MyPos, AimDir, AimPos, CurPt, 0, true) >= 0;
		}
		if(!CurHasTarget)
		{
			int BestWeapon = -1;
			float BestDistSq = 0.0f;
			for(int w = 0; w < NUM_WEAPONS_AIM - 1; w++)
			{
				if(!m_AimBotWeapons[w].m_Enabled || !m_AimBotWeapons[w].m_AutoSwitchWeapon)
					continue;
				if(m_AimBotWeapons[w].m_OffWhileFreeze && (WeFrozen || (m_AimBotWeapons[w].m_FngFreeze && Weapon == WEAPON_NINJA)))
					continue;
				vec2 Pt;
				const int t = PgFindTarget(World, m_AimBotWeapons[w], w, LocalId, MyPos, AimDir, AimPos, Pt, 0);
				if(t < 0)
					continue;
				const float DistSq = length_squared(World.GetCharacterById(t)->Core()->m_Pos - MyPos);
				if(BestWeapon < 0 || DistSq < BestDistSq)
				{
					BestWeapon = w;
					BestDistSq = DistSq;
				}
			}
			if(BestWeapon >= 0)
				Input.m_WantedWeapon = BestWeapon + 1;
		}
		// Edge/Trigger aim modes fire on the shot the engine will produce this
		// tick — one isolated sandbox tick, same recipe as the network path.
		bool WillFire = false;
		if(Weapon >= 0 && Weapon < NUM_WEAPONS_AIM - 1 && m_AimBotWeapons[Weapon].m_Enabled &&
			(m_AimBotWeapons[Weapon].m_AimMode == 0 || m_AimBotWeapons[Weapon].m_AimMode == 1))
		{
			const int TickBefore = pChar->GetAttackTick();
			CGameWorld Future;
			Future.CopyWorldIsolated(&World);
			if(CCharacter *pFuture = Future.GetCharacterById(LocalId))
			{
				CNetObj_PlayerInput FutureInput = Input;
				pFuture->OnDirectInput(&FutureInput);
				Future.m_GameTick = Future.GameTick() + 1;
				pFuture->OnPredictedInput(&FutureInput);
				Future.Tick();
				if(CCharacter *pAfter = Future.GetCharacterById(LocalId))
					WillFire = pAfter->GetAttackTick() != TickBefore;
			}
		}
		bool SmoothSilentApplied = false;
		if(Weapon >= 0 && Weapon < NUM_WEAPONS_AIM - 1 && m_AimBotWeapons[Weapon].m_Enabled)
		{
			const SWeaponSettings &s = m_AimBotWeapons[Weapon];
			const bool FreezePaused = s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && Weapon == WEAPON_NINJA));
			const bool Trigger = (s.m_AimMode >= 2) ? true : WillFire;
			if(Trigger && !FreezePaused)
			{
				vec2 AimPt;
				const int t = PgFindTarget(World, s, Weapon, LocalId, MyPos, AimDir, AimPos, AimPt, 0);
				if(t >= 0)
				{
					PgApplyAim(s, MyPos, AimPt, Input, Mouse, Tick);
					if(s.m_AimMode == 3 && s.m_Silent)
						SmoothSilentApplied = true;
				}
			}
		}
		bool AnyHookChannel = false;
		for(int EntityMode = 0; EntityMode <= NUM_HOOK_ENTITIES && !AnyHookChannel; EntityMode++)
			AnyHookChannel = AimBotHookSettings(EntityMode).m_Enabled;
		const bool Hook = Input.m_Hook != 0;
		if(!Hook && m_PgPrevHook)
			for(auto &State : m_aPgHookJitter)
				State.m_Valid = false;
		const bool HookPredictEnabled = AimBotHookSettings(0).m_Enabled;
		if(AnyHookChannel && (HookPredictEnabled || !PgHookAimOnEntity(World, LocalId, MyPos, AimDir)))
		{
			const float MyAngle = atan2f(AimDir.y, AimDir.x);
			int BestChannel = -1;
			int BestTarget = -1;
			float BestAngle = 1e18f;
			vec2 BestPt = vec2(0, 0);
			for(int EntityMode = 0; EntityMode <= NUM_HOOK_ENTITIES; EntityMode++)
			{
				const SWeaponSettings &s = AimBotHookSettings(EntityMode);
				if(!s.m_Enabled)
					continue;
				if(s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && Weapon == WEAPON_NINJA)))
					continue;
				const bool Trigger = (s.m_AimMode >= 2) ? true : (Hook && !m_PgPrevHook);
				if(!Trigger)
					continue;
				vec2 AimPt;
				const int t = PgFindTarget(World, s, 6, LocalId, MyPos, AimDir, AimPos, AimPt, EntityMode, false,
					&m_aPgHookJitter[EntityMode]);
				if(t < 0)
					continue;
				const vec2 ToAim = AimPt - MyPos;
				if(length_squared(ToAim) < 0.0001f)
					continue;
				const float Ang = fabsf(atan2f(sinf(MyAngle - atan2f(ToAim.y, ToAim.x)), cosf(MyAngle - atan2f(ToAim.y, ToAim.x))));
				if(BestChannel < 0 || Ang < BestAngle)
				{
					BestChannel = EntityMode;
					BestTarget = t;
					BestAngle = Ang;
					BestPt = AimPt;
				}
			}
			if(BestChannel >= 0)
			{
				const SWeaponSettings &s = AimBotHookSettings(BestChannel);
				PgApplyAim(s, MyPos, BestPt, Input, Mouse, Tick);
				if(s.m_AimMode == 3 && s.m_Silent)
					SmoothSilentApplied = true;
			}
		}
		if(!SmoothSilentApplied)
			m_PgSilentSmoothInit = false;
		m_PgPrevHook = Hook;
	}
	if(g_Config.m_KxTriggerBot)
	{
		if(m_PgTriggerLastTick != Tick)
		{
			m_PgTriggerLastTick = Tick;
			bool CurHasTarget = false;
		if(Weapon >= 0 && Weapon < NUM_WEAPONS_TRIGGER - 1 && m_TriggerBotWeapons[Weapon].m_Enabled)
		{
			vec2 CurPt;
			CurHasTarget = PgFindTarget(World, m_TriggerBotWeapons[Weapon], Weapon, LocalId, MyPos, AimDir, AimPos, CurPt, 0, true) >= 0;
		}
		if(!CurHasTarget)
		{
			int BestWeapon = -1;
			float BestDistSq = 0.0f;
			for(int w = 0; w < NUM_WEAPONS_TRIGGER - 1; w++)
			{
				if(!m_TriggerBotWeapons[w].m_Enabled || !m_TriggerBotWeapons[w].m_AutoSwitchWeapon)
					continue;
				if(m_TriggerBotWeapons[w].m_OffWhileFreeze && (WeFrozen || (m_TriggerBotWeapons[w].m_FngFreeze && Weapon == WEAPON_NINJA)))
					continue;
				vec2 Pt;
				const int t = PgFindTarget(World, m_TriggerBotWeapons[w], w, LocalId, MyPos, AimDir, AimPos, Pt, 0);
				if(t < 0)
					continue;
				const float DistSq = m_FoundEntityTarget ? length_squared(Pt - MyPos) : length_squared(World.GetCharacterById(t)->Core()->m_Pos - MyPos);
				if(BestWeapon < 0 || DistSq < BestDistSq)
				{
					BestWeapon = w;
					BestDistSq = DistSq;
				}
			}
			if(BestWeapon >= 0)
				Input.m_WantedWeapon = BestWeapon + 1;
		}
		// Refresh the aim direction after the AimBot may have moved it.
		AimPos = Mouse;
		AimDir = normalize(AimPos);
		if(length(AimDir) < 0.001f)
			AimDir = vec2(1, 0);
		for(int w = 0; w < NUM_WEAPONS_TRIGGER - 1; w++)
		{
			const SWeaponSettings &s = m_TriggerBotWeapons[w];
			const bool Paused = s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && Weapon == WEAPON_NINJA));
			if(w != Weapon || !s.m_Enabled || Paused)
				StopTriggerChannel(m_aPgTriggerFireStates[w], Input, false, Input.m_Fire);
		}
		for(int EntityMode = 0; EntityMode <= NUM_HOOK_ENTITIES; EntityMode++)
		{
			const SWeaponSettings &s = TriggerBotHookSettings(EntityMode);
			const bool Paused = s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && Weapon == WEAPON_NINJA));
			if(!s.m_Enabled || Paused)
				StopTriggerChannel(m_PgTriggerHookStates[EntityMode], Input, true, Input.m_Fire);
		}
		if(Weapon >= 0 && Weapon < NUM_WEAPONS_TRIGGER - 1)
		{
			const SWeaponSettings &s = m_TriggerBotWeapons[Weapon];
			const bool Paused = s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && Weapon == WEAPON_NINJA));
			if(s.m_Enabled && !Paused)
				PgTriggerChannel(World, s, Weapon, false, LocalId, MyPos, AimDir, AimPos, Weapon, WeFrozen, 0, m_aPgTriggerFireStates[Weapon], Input, Mouse);
		}
		const int HookBase = Input.m_Hook;
		bool HookHold = false;
		bool HookRelease = false;
		for(int EntityMode = 0; EntityMode <= NUM_HOOK_ENTITIES; EntityMode++)
		{
			const SWeaponSettings &s = TriggerBotHookSettings(EntityMode);
			const bool Paused = s.m_OffWhileFreeze && (WeFrozen || (s.m_FngFreeze && Weapon == WEAPON_NINJA));
			if(!s.m_Enabled || Paused)
				continue;
			STriggerChannelState &State = m_PgTriggerHookStates[EntityMode];
			const bool WasHeld = State.m_InputHeld;
			const bool WasActive = State.m_WasActive;
			PgTriggerChannel(World, s, 6, true, LocalId, MyPos, AimDir, AimPos, Weapon, WeFrozen, EntityMode, State, Input, Mouse);
			if(State.m_InputHeld)
				HookHold = true;
			else if(WasHeld || WasActive)
				HookRelease = true;
		}
		if(HookHold)
			Input.m_Hook = 1;
		else if(HookRelease)
			Input.m_Hook = 0;
		else
			Input.m_Hook = HookBase;
		}
	}
	else
	{
		for(auto &State : m_aPgTriggerFireStates)
			StopTriggerChannel(State, Input, false, Input.m_Fire);
		for(auto &State : m_PgTriggerHookStates)
			StopTriggerChannel(State, Input, true, Input.m_Fire);
	}
}

void CAimBot::ConAimBot(IConsole::IResult *pResult, void *pUserData)
{
        (void)pUserData;
        g_Config.m_KxAimBot = pResult->GetInteger(0) != 0;
}

void CAimBot::ConTriggerBot(IConsole::IResult *pResult, void *pUserData)
{
        (void)pUserData;
        g_Config.m_KxTriggerBot = pResult->GetInteger(0) != 0;
}
