#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>

#include <chrono>
#include <thread>

// =========================================================
// HELPERS PATHFINDER — the whole movement stack, one module
// =========================================================
// Layers, top to bottom (all in this file on purpose):
//
//   1. ComputePathfinder / ComputePathfinderRescue
//      Grid guidance field (m_pfDist): both targeting and rescue use
//      the Pathfinder tab's FMM fill (PfBfsFill); rescue runs it in
//      two phases — freeze impassable first, freeze passable only
//      when nothing else reaches the bot.
//   2. ComputeFlowForTile / RescueFlowForTile / GetMovementFromFlow
//      Per-tile direction extraction from the field (rays + LOS for
//      targeting, field gradient for rescue) and the quantised
//      left/right/jump output used as fallback.
//   3. ComputeHelpersPath / ApplyHelpersPlan
//      The physics plan: greedy 12-tick windows of real CCharacter
//      simulation (other players included — their hooks and hammers
//      are real) scored by progress along the field.  Any freeze
//      contact kills a window.  This is what actually walks the bot.
//   4. RenderPackage / RenderVectorField
//      Debug rendering of the plan and the field.
// =========================================================

void CBotNet::ComputePathfinder(int botTX, int botTY, int targetTX, int targetTY, CBotNetDummy &State)
{
	if(!m_MapGridLoaded || m_MapWidth <= 0 || m_MapHeight <= 0)
		return;

	targetTX = pf_clamp(targetTX, 0, m_MapWidth - 1);
	targetTY = pf_clamp(targetTY, 0, m_MapHeight - 1);
	botTX = pf_clamp(botTX, 0, m_MapWidth - 1);
	botTY = pf_clamp(botTY, 0, m_MapHeight - 1);

	if(!IsTileWalkable(targetTX, targetTY) || !IsTileWalkable(botTX, botTY))
	{
		State.m_PathFound = false;
		State.m_RescueField = false;
		State.m_FlowThroughFreeze = false;
		State.m_FlowDir = vec2(0, 0);
		State.m_PfHookTile = vec2(0, 0);
		return;
	}

	// Single source = the target tile; freeze tiles are WALLS — the
	// physics plan must never touch freeze.  Solver = the tab's FMM
	// fill (PfBfsFill), the same one rescue uses.
	auto fnTileWalk = [this](int x, int y) -> bool {
		return x >= 0 && y >= 0 && x < m_MapWidth && y < m_MapHeight && IsTileWalkable(x, y);
	};
	auto fnTileFreeze = [this](int x, int y) -> bool {
		return IsTileFreeze(x, y);
	};
	std::vector<std::pair<int, int>> sources{{targetTX, targetTY}};
	PfBfsFill(m_pfDist, m_MapWidth, m_MapHeight, sources, fnTileWalk, fnTileFreeze, false);
	bool reached = m_pfDist[botTY * m_MapWidth + botTX] < 1e17f;

	State.m_PathFound = reached;
	State.m_RescueField = false; // targeting field — not the rescue FMM
	State.m_FlowThroughFreeze = false; // targeting never crosses freeze
	State.m_LastTargetTX = targetTX;
	State.m_LastTargetTY = targetTY;
	State.m_LastBotTX = botTX;
	State.m_LastBotTY = botTY;

	if(reached)
		ComputeFlowForTile(botTY, botTX, State);
	else
	{
		State.m_FlowDir = vec2(0, 0);
		State.m_PfHookTile = vec2(0, 0);
	}
}

// =========================================================
// PATHFINDER RESCUE — safe-tile FMM field around a frozen ally
// =========================================================
// Ray-fan around the (frozen) target collects walkable, non-freeze
// tiles within hook reach — candidate "safe spots" the bot can pull
// the target to.  All of them seed the SAME field solver the
// Pathfinder tab uses (PfBfsFill, multi-source FMM/Eikonal), in the
// tab's two phases: Phase 1 freeze impassable; only if Phase 1 did
// not reach the bot, Phase 2 refills with freeze passable — a risky
// rescue beats no rescue.  Helpers does NOT read KxPfFreezeSupport:
// Phase 2 always runs when it is needed.
// The flow is the tab-style gradient — descend to the neighbor with
// the lowest field value (RescueFlowForTile).
// =========================================================

void CBotNet::ComputePathfinderRescue(int botTX, int botTY, int targetTX, int targetTY, CBotNetDummy &State)
{
	State.m_PathFound = false;
	State.m_FlowDir = vec2(0, 0);
	State.m_RescueField = false;
	State.m_FlowThroughFreeze = false;
	if(!m_MapGridLoaded || m_MapWidth <= 0 || m_MapHeight <= 0)
		return;

	targetTX = pf_clamp(targetTX, 0, m_MapWidth - 1);
	targetTY = pf_clamp(targetTY, 0, m_MapHeight - 1);
	botTX = pf_clamp(botTX, 0, m_MapWidth - 1);
	botTY = pf_clamp(botTY, 0, m_MapHeight - 1);

	if(!IsTileWalkable(botTX, botTY))
		return;

	const int rays = 24;
	int hookRadiusTiles = pf_max(1, (int)(g_Config.m_KxHookDist / 32.0f));

	// All safe spots around the ally seed the field together
	// (multi-source, same as the tab seeds its finish tiles).
	std::vector<std::pair<int, int>> vSources;
	for(int i = 0; i < rays; i++)
	{
		float angle = 2.0f * pi * i / rays;
		float rayDX = cosf(angle);
		float rayDY = sinf(angle);

		for(int step = 1; step <= hookRadiusTiles; step++)
		{
			int tc = targetTX + (int)roundf(rayDX * step);
			int tr = targetTY + (int)roundf(rayDY * step);

			if(tc < 0 || tr < 0 || tc >= m_MapWidth || tr >= m_MapHeight)
				break;
			if(!IsTileWalkable(tc, tr))
				break;
			if(IsTileFreeze(tc, tr))
				continue;
			vSources.emplace_back(tc, tr);
		}
	}

	if(vSources.empty())
		return;

	auto fnTileWalk = [this](int x, int y) -> bool {
		return x >= 0 && y >= 0 && x < m_MapWidth && y < m_MapHeight && IsTileWalkable(x, y);
	};
	auto fnTileFreeze = [this](int x, int y) -> bool {
		return IsTileFreeze(x, y);
	};

	// Phase 1: freeze impassable.  Phase 2 (only when Phase 1 did not
	// reach the bot): freeze passable — the tab's two-phase fill.
	// The flag tells the movement layer the flow legitimately crosses
	// freeze, so the survival veto stands down for this field.
	PfBfsFill(m_pfDist, m_MapWidth, m_MapHeight, vSources, fnTileWalk, fnTileFreeze, false);
	bool throughFreeze = m_pfDist[botTY * m_MapWidth + botTX] >= 1e17f;
	if(throughFreeze)
		PfBfsFill(m_pfDist, m_MapWidth, m_MapHeight, vSources, fnTileWalk, fnTileFreeze, true);
	if(m_pfDist[botTY * m_MapWidth + botTX] >= 1e17f)
		return; // no route at all — neither around nor through the pool

	State.m_PathFound = true;
	State.m_RescueField = true;
	State.m_FlowThroughFreeze = throughFreeze;
	State.m_LastTargetTX = targetTX;
	State.m_LastTargetTY = targetTY;
	State.m_LastBotTX = botTX;
	State.m_LastBotTY = botTY;
	RescueFlowForTile(botTY, botTX, State);
}

// =========================================================
// RESCUE FLOW — tab-style gradient: from the tile, step to the
// 8-neighbor with the lowest field value (the same descent
// RenderVectorField draws as arrows).
// =========================================================
void CBotNet::RescueFlowForTile(int r, int c, CBotNetDummy &State)
{
	State.m_PfHookTile = vec2(0, 0);

	if(!m_MapGridLoaded || r < 0 || c < 0 || r >= m_MapHeight || c >= m_MapWidth)
	{
		State.m_FlowDir = vec2(0, 0);
		return;
	}

	int idx = r * m_MapWidth + c;
	if(m_pfDist[idx] >= 1e17f)
	{
		State.m_FlowDir = vec2(0, 0);
		return;
	}

	float bestDist = m_pfDist[idx];
	float bestDX = 0, bestDY = 0;
	int dr[] = {-1, 1, 0, 0, -1, -1, 1, 1};
	int dc[] = {0, 0, -1, 1, -1, 1, -1, 1};

	for(int d = 0; d < 8; d++)
	{
		int nr = r + dr[d];
		int nc = c + dc[d];
		if(nr < 0 || nc < 0 || nr >= m_MapHeight || nc >= m_MapWidth)
			continue;
		int nIdx = nr * m_MapWidth + nc;
		if(m_pfDist[nIdx] < bestDist)
		{
			bestDist = m_pfDist[nIdx];
			bestDX = (float)(nc - c);
			bestDY = (float)(nr - r);
		}
	}

	float len = sqrtf(bestDX * bestDX + bestDY * bestDY);
	if(len > 0.001f)
		State.m_FlowDir = vec2(bestDX / len, bestDY / len);
	else
		State.m_FlowDir = vec2(0, 0);
}

// =========================================================
// FLOW EXTRACTION — best direction for one tile from m_pfDist
// =========================================================

void CBotNet::ComputeFlowForTile(int r, int c, CBotNetDummy &State)
{
	State.m_PfHookTile = vec2(0, 0);

	if(!m_MapGridLoaded)
		return;
	if(r < 0 || c < 0 || r >= m_MapHeight || c >= m_MapWidth)
		return;

	int idx = r * m_MapWidth + c;
	if(m_pfDist[idx] >= 1e17f)
	{
		State.m_FlowDir = vec2(0, 0);
		return;
	}

	float currentD = m_pfDist[idx];
	float bestDist = currentD;
	float bestDX = 0, bestDY = 0;
	const int rays = 24;

	// FMM rays — walkable tiles with lower distance that are directly
	// reachable (line of sight).  A freeze tile stops the ray: the flow
	// must never point into or across freeze (the physics plan refuses
	// freeze, and the grid fallback would walk the bot straight in).
	for(int i = 0; i < rays; i++)
	{
		float angle = 2.0f * pi * i / rays;
		float rayDX = cosf(angle);
		float rayDY = sinf(angle);

		for(int step = 1; step <= 8; step++)
		{
			int tr = r + (int)roundf(rayDY * step);
			int tc = c + (int)roundf(rayDX * step);
			if(tr < 0 || tc < 0 || tr >= m_MapHeight || tc >= m_MapWidth)
				break;
			if(!IsTileWalkable(tc, tr))
				break;
			if(IsTileFreeze(tc, tr))
				break;

			int fIdx = tr * m_MapWidth + tc;
			float adjustedDist = m_pfDist[fIdx];

			if(adjustedDist < currentD && HasLineOfSightTiles(r, c, tr, tc))
			{
				if(adjustedDist < bestDist)
				{
					bestDist = adjustedDist;
					float dx = (tc + 0.5f) - (c + 0.5f);
					float dy = (tr + 0.5f) - (r + 0.5f);
					float len = sqrtf(dx * dx + dy * dy);
					if(len > 0.001f)
					{
						bestDX = dx / len;
						bestDY = dy / len;
					}
				}
			}
		}
	}

	float len = sqrtf(bestDX * bestDX + bestDY * bestDY);
	if(len > 0.001f)
		State.m_FlowDir = vec2(bestDX / len, bestDY / len);
	else
		State.m_FlowDir = vec2(0, 0);
}

void CBotNet::GetMovementFromFlow(const CBotNetDummy &State, bool &outLeft, bool &outRight, bool &outJump)
{
	outLeft = false;
	outRight = false;
	outJump = false;

	if(State.m_FlowDir.x == 0.0f && State.m_FlowDir.y == 0.0f)
		return;

	float angle = atan2f(State.m_FlowDir.y, State.m_FlowDir.x);
	float snap = roundf(angle / (pi / 4.0f)) * (pi / 4.0f);

	float snapX = cosf(snap);
	float snapY = sinf(snap);

	if(snapX > 0.5f)
		outRight = true;
	else if(snapX < -0.5f)
		outLeft = true;

	if(snapY < -0.5f)
		outJump = true;
}

// =========================================================
// BLOCK PHYSICS PLAN — greedy on-the-fly builder
// =========================================================
//
// No tree, no A*, no backtracking, no background thread.
// The plan is built ON THE FLY, one window at a time:
//
//   1. From the current simulated state build the tab's candidate
//      inputs (walk dir x jump aim-up, hook steering while attached,
//      raycast-validated hook fan while idle).
//   2. Simulate every candidate for a short window (12 ticks) with
//      the real CCharacter physics — DDNet freeze/death logic plus
//      the tab's PfCheckFreeze anti-skip.  Death or ANY freeze
//      contact = candidate fails.
//   3. Take the window with the best progress along the freeze-
//      walled m_pfDist field, append it to the plan, advance the
//      simulated state, repeat until the goal / stall / length cap.
//
// When no candidate makes progress the plan simply ends there: the
// replay runs it, then the grid-flow fallback moves the bot and a
// fresh plan is built from the new position.
// =========================================================

// Snapshot of one simulated state
struct KHelpersState
{
	vec2 Pos, Vel, HookPos, HookDir;
	int HookState, HookTick, Jumped, JumpedTotal;
};

// Snapshot of another player kept in the planning world (see ComputeHelpersPath)
struct KHelpersOtherState
{
	int Id;
	CCharacterCore Core;
	int FreezeTime;
};

static void KHelpersReadState(CCharacter *pBot, KHelpersState &st)
{
	CCharacterCore c = pBot->GetCore();
	st.Pos = c.m_Pos;
	st.Vel = c.m_Vel;
	st.HookState = c.m_HookState;
	st.HookPos = c.m_HookPos;
	st.HookDir = c.m_HookDir;
	st.HookTick = c.m_HookTick;
	st.Jumped = c.m_Jumped;
	st.JumpedTotal = c.m_JumpedTotal;
}

// Mirror PfSpawnSimBot: m_FreezeStart is reset so the sim's Freeze()
// is not suppressed by the real core's anti-flicker.
static void KHelpersWriteState(CCharacter *pBot, const KHelpersState &st, int FreezeTime)
{
	CCharacterCore c = pBot->GetCore();
	c.m_Pos = st.Pos;
	c.m_Vel = st.Vel;
	c.m_HookState = st.HookState;
	c.m_HookPos = st.HookPos;
	c.m_HookDir = st.HookDir;
	c.m_HookTick = st.HookTick;
	c.m_Jumped = st.Jumped;
	c.m_JumpedTotal = st.JumpedTotal;
	c.m_FreezeStart = (FreezeTime > 0) ? 0x7FFFFFFF : 0;
	c.m_FreezeEnd = 0;
	pBot->SetCore(c);
	pBot->m_Pos = st.Pos;
	pBot->m_FreezeTime = FreezeTime;
}

// The tab's PfBuildTickCandidates — verbatim: walk dir x jump with aim up,
// hook steering while attached (aim at the hook), raycast-validated hook
// fan while idle (fan -5/6 pi .. +5/6 pi, aim = 256 * (cos, sin), jump 0).
// A hook angle whose line passes through another tee is rejected: the hook
// would grab the tee instead of the wall the plan expects.
static int KHelpersBuildCandidates(const KHelpersState &cur, CGameWorld *pWorld, CCharacter *pBot, CCollision *pColl,
	float hookLength, int HookAngles, CNetObj_PlayerInput aOut[128])
{
	int n = 0;
	static const int aDirs[] = {-1, 0, 1};
	auto add = [&](int dir, int jump, int hook, int tx, int ty) {
		if(n >= 128)
			return;
		CNetObj_PlayerInput &in = aOut[n];
		mem_zero(&in, sizeof(in));
		in.m_Direction = dir;
		in.m_Jump = jump;
		in.m_Hook = hook;
		in.m_TargetX = tx;
		in.m_TargetY = ty;
		n++;
	};
	for(int d = 0; d < 3; d++)
	{
		for(int j = 0; j < 2; j++)
			add(aDirs[d], j, 0, aDirs[d] * 256, -256);
	}
	const bool hookIdle = (cur.HookState == HOOK_IDLE);
	const bool hookActive = (cur.HookState == HOOK_FLYING || cur.HookState == HOOK_GRABBED);
	if(hookActive)
	{
		int tx = (int)(cur.HookPos.x - cur.Pos.x);
		int ty = (int)(cur.HookPos.y - cur.Pos.y);
		for(int d = 0; d < 3; d++)
		{
			for(int j = 0; j < 2; j++)
				add(aDirs[d], j, 1, tx, ty);
		}
	}
	if(hookIdle)
	{
		for(int a = 0; a < HookAngles; a++)
		{
			float t = (float)a / (float)(HookAngles - 1 < 1 ? 1 : HookAngles - 1);
			float angle = (-5.0f / 6.0f) * pi + t * (10.0f / 6.0f) * pi;
			vec2 rayEnd = cur.Pos + vec2(cosf(angle), sinf(angle)) * hookLength;
			vec2 hitPos;
			int hit = pColl->IntersectLineTeleHook(cur.Pos, rayEnd, &hitPos, nullptr);
			if(!(hit == TILE_SOLID || hit == TILE_TELEINHOOK || (hit > 0 && hit != TILE_NOHOOK && hit != TILE_DEATH)))
				continue;
			// The hook stops on the first tee in the way — reject the angle
			// when another player sits between the bot and the hook point.
			vec2 CharHitPos;
			if(pWorld->IntersectCharacter(cur.Pos, hitPos, CCharacterCore::PhysicalSize(), CharHitPos, pBot))
				continue;
			int tx = (int)(cosf(angle) * 256.0f);
			int ty = (int)(sinf(angle) * 256.0f);
			for(int d = 0; d < 3; d++)
				add(aDirs[d], 0, 2, tx, ty);
		}
	}
	return n;
}

// =========================================================
// Main-thread greedy planner: no tree, no rollback
// =========================================================
void CBotNet::ComputeHelpersPath(int Dummy, const vec2 &MyPos, int botTX, int botTY, int targetTX, int targetTY, CBotNetDummy &State)
{
	// The freeze-walled grid field must be ready
	if(!m_MapGridLoaded || !m_pfDist || m_MapWidth <= 0 || m_MapHeight <= 0)
		return;
	if(botTX < 0 || botTY < 0 || botTX >= m_MapWidth || botTY >= m_MapHeight)
		return;
	if(m_pfDist[botTY * m_MapWidth + botTX] >= 1e17f)
		return; // no safe route from this tile at all

	CGameClient *pGame = GameClient();
	int PredictedCharId = (Dummy == g_Config.m_ClDummy) ? pGame->m_Snap.m_LocalClientId : Dummy;
	if(!pGame->m_PredictedWorld.GetCharacterById(PredictedCharId))
		return;

	// Planning world: non-character entities are stripped, but other players
	// STAY — their hooks can grab the bot mid-plan, their hammer pushes are
	// real, and hook grabs on them are real.  Crucial for rescue, where the
	// bot works right next to freeze and can be yanked into it any moment.
	CGameWorld FutureWorld;
	FutureWorld.CopyWorld(&pGame->m_PredictedWorld);
	for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; Type++)
	{
		if(Type == CGameWorld::ENTTYPE_CHARACTER)
			continue;
		std::vector<CEntity *> vRemove;
		for(CEntity *pEnt = FutureWorld.FindLast(Type); pEnt; pEnt = pEnt->TypePrev())
			vRemove.push_back(pEnt);
		for(CEntity *pEnt : vRemove)
			FutureWorld.RemoveEntity(pEnt);
	}

	CCharacter *pBot = FutureWorld.GetCharacterById(PredictedCharId);
	if(!pBot)
		return;
	if(pBot->m_FreezeTime > 0)
	{
		State.m_HelpersPlan.Reset(); // frozen right now — nothing to plan
		return;
	}

	CCollision *pColl = FutureWorld.Collision();
	if(!pColl)
		return;

	int StartTick = FutureWorld.GameTick();

	// Planner parameters
	const int WindowTicks = 12;   // lookahead per step
	const int MaxPlanTicks = 512; // hard length cap
	const int HookAngles = 24;
	float hookLength = 380.0f;
	{
		float hl = pBot->GetCore().m_Tuning.m_HookLength;
		if(hl > 1.0f && hl < 10000.0f)
			hookLength = hl;
	}

	// distance along the freeze-walled field
	auto fieldDist = [&](const vec2 &pos) -> float {
		int tx = pf_clamp((int)(pos.x / 32.0f), 0, m_MapWidth - 1);
		int ty = pf_clamp((int)(pos.y / 32.0f), 0, m_MapHeight - 1);
		return m_pfDist[ty * m_MapWidth + tx];
	};

	KHelpersState cur;
	KHelpersReadState(pBot, cur);
	int curFreeze = pBot->m_FreezeTime; // 0 here (frozen rejected above)

	CNetObj_PlayerInput aPlan[HELPERS_MAX_TICKS];
	int count = 0;
	std::vector<vec2> vPath;
	vPath.reserve(MaxPlanTicks + 1);
	vPath.push_back(cur.Pos);

	float lastDist = fieldDist(cur.Pos);
	bool reachedGoal = (lastDist <= 0.5f);

	// === Greedy on-the-fly build: window by window, no rollback ===
	while(!reachedGoal && count + WindowTicks <= MaxPlanTicks)
	{
		CNetObj_PlayerInput aCands[128];
		int nCands = KHelpersBuildCandidates(cur, &FutureWorld, pBot, pColl, hookLength, HookAngles, aCands);

		// Snapshot the other players at the window's start: every candidate
		// must simulate from the identical world state so the comparison is
		// fair and their physics stays deterministic.
		KHelpersOtherState aOthers[MAX_CLIENTS];
		int numOthers = 0;
		for(int i = 0; i < MAX_CLIENTS; i++)
		{
			if(i == PredictedCharId)
				continue;
			CCharacter *pOther = FutureWorld.GetCharacterById(i);
			if(!pOther)
				continue;
			aOthers[numOthers].Id = i;
			aOthers[numOthers].Core = pOther->GetCore();
			aOthers[numOthers].FreezeTime = pOther->m_FreezeTime;
			numOthers++;
		}
		auto fnRestoreOthers = [&]() {
			for(int oi = 0; oi < numOthers; oi++)
			{
				CCharacter *pOther = FutureWorld.GetCharacterById(aOthers[oi].Id);
				if(!pOther)
					continue;
				pOther->SetCore(aOthers[oi].Core);
				pOther->m_Pos = aOthers[oi].Core.m_Pos;
				pOther->m_FreezeTime = aOthers[oi].FreezeTime;
			}
		};

		float bestScore = -1e9f;
		bool haveBest = false;
		int bestFreezeTicks = -1;
		CNetObj_PlayerInput aBestWin[WindowTicks];
		vec2 aBestWinPos[WindowTicks];
		KHelpersState bestEnd = cur;

		for(int ci = 0; ci < nCands; ci++)
		{
			KHelpersWriteState(pBot, cur, curFreeze);
			fnRestoreOthers();

			CNetObj_PlayerInput aWin[WindowTicks];
			vec2 aWinPos[WindowTicks];
			bool failed = false;
			int adjTicks = 0;
			int freezeTicks = 0;
			vec2 prevPos = cur.Pos;

			for(int t = 0; t < WindowTicks; t++)
			{
				CNetObj_PlayerInput in = aCands[ci];
				if(in.m_Jump && t > 0)
					in.m_Jump = 0; // single jump impulse per window

				int Tick = StartTick + count + t + 1;
				pBot->OnDirectInput(&in);
				FutureWorld.m_GameTick = Tick;
				pBot->OnPredictedInput(&in);
				FutureWorld.Tick();
				if(!FutureWorld.GetCharacterById(PredictedCharId))
				{
					failed = true; // died
					break;
				}

				// Tab-exact anti-skip freeze check (PfCheckFreeze = 1:1 copy
				// of DDNet HandleTiles) after the engine tick; ANY freeze
				// contact (engine or check) fails the candidate.
				if(pBot->m_FreezeTime <= 0)
					PfCheckFreeze(&FutureWorld, pBot, prevPos, pBot->m_Pos);
				if(pBot->m_FreezeTime > 0)
				{
					// Freeze contact is no longer an instant discard: a HUGE
					// penalty (see score) ranks it below every clean candidate,
					// and it can never be committed to the plan (guard below).
					freezeTicks++;
					break;
				}

				aWin[t] = in;
				aWinPos[t] = pBot->m_Pos;
				prevPos = pBot->m_Pos;

				// soft margin — discourage hugging freeze
				int ptx = pf_clamp((int)(pBot->m_Pos.x / 32.0f), 0, m_MapWidth - 1);
				int pty = pf_clamp((int)(pBot->m_Pos.y / 32.0f), 0, m_MapHeight - 1);
				bool adj = false;
				for(int oy = -1; oy <= 1 && !adj; oy++)
					for(int ox = -1; ox <= 1 && !adj; ox++)
						if(IsTileFreeze(pf_clamp(ptx + ox, 0, m_MapWidth - 1), pf_clamp(pty + oy, 0, m_MapHeight - 1)))
							adj = true;
				if(adj)
					adjTicks++;
			}
			if(failed)
				continue;

			float endDist = fieldDist(pBot->m_Pos);
			if(endDist >= 1e17f)
				continue; // wandered off the safe route

			// HUGE freeze penalty — 10000 per contact tick dwarfs any distance
			// progress, so a clean candidate always beats a freezing one.
			float score = (lastDist - endDist) - (float)adjTicks * 0.05f -
				(float)freezeTicks * 10000.0f;
			if(score > bestScore)
			{
				bestScore = score;
				bestFreezeTicks = freezeTicks;
				KHelpersReadState(pBot, bestEnd);
				for(int t = 0; t < WindowTicks; t++)
				{
					aBestWin[t] = aWin[t];
					aBestWinPos[t] = aWinPos[t];
				}
				haveBest = true;
			}
		}

		// No CLEAN candidate made progress — the plan ends here while it is
		// still freeze-free.  A freeze-tainted candidate is never committed:
		// its huge penalty keeps it below the progress threshold.  The replay
		// runs the clean prefix and the fallback takes over from a safe spot.
		if(!haveBest || bestScore <= 0.01f || bestFreezeTicks > 0)
			break;

		// Land the whole world on the chosen candidate's end state: re-run the
		// winning window once (other players included) so the next window is
		// simulated from exactly the state the winner was evaluated in.
		KHelpersWriteState(pBot, cur, curFreeze);
		fnRestoreOthers();
		for(int t = 0; t < WindowTicks; t++)
		{
			CNetObj_PlayerInput in = aBestWin[t];
			if(in.m_Jump && t > 0)
				in.m_Jump = 0;
			int Tick = StartTick + count + t + 1;
			pBot->OnDirectInput(&in);
			FutureWorld.m_GameTick = Tick;
			pBot->OnPredictedInput(&in);
			FutureWorld.Tick();
		}

		for(int t = 0; t < WindowTicks; t++)
		{
			aPlan[count + t] = aBestWin[t];
			vPath.push_back(aBestWinPos[t]);
		}
		count += WindowTicks;
		cur = bestEnd;

		lastDist = fieldDist(cur.Pos);
		int ctx = pf_clamp((int)(cur.Pos.x / 32.0f), 0, m_MapWidth - 1);
		int cty = pf_clamp((int)(cur.Pos.y / 32.0f), 0, m_MapHeight - 1);
		if(lastDist <= 0.5f || (ctx == targetTX && cty == targetTY))
			reachedGoal = true;
	}

	if(count == 0)
	{
		State.m_HelpersPlan.Reset(); // nothing to do — grid-flow fallback
		return;
	}

	// === Store the plan ===
	CHelpersPlan &cache = State.m_HelpersPlan;
	cache.Reset();
	memcpy(cache.aInputs, aPlan, sizeof(CNetObj_PlayerInput) * count);
	cache.NumTicks = count;
	cache.CurrentTick = 0;
	cache.ComputeTick = Client()->GameTick(g_Config.m_ClDummy);
	cache.TargetTX = targetTX;
	cache.TargetTY = targetTY;
	cache.BotPos = MyPos;
	cache.vPath = vPath;
}

void CBotNet::ApplyHelpersPlan(int Dummy, CNetObj_PlayerInput *pInput, CBotNetDummy &State)
{
	CHelpersPlan &cache = State.m_HelpersPlan;
	if(!cache.IsValid())
		return;

	CGameClient *pGame = GameClient();

	if(cache.CurrentTick < cache.NumTicks)
	{
		CNetObj_PlayerInput &src = cache.aInputs[cache.CurrentTick];

		// Apply direction
		if(Dummy == g_Config.m_ClDummy)
		{
			pGame->m_Controls.m_aInputDirectionLeft[Dummy] = (src.m_Direction < 0) ? 1 : 0;
			pGame->m_Controls.m_aInputDirectionRight[Dummy] = (src.m_Direction > 0) ? 1 : 0;
		}
		else
		{
			pInput->m_Direction = src.m_Direction;
		}

		// Apply jump
		pInput->m_Jump = src.m_Jump;

		// Apply hook and aim — exactly as planned. The plan is simulated
		// with freeze as a dead branch, so any hand-of-god hook edit here
		// would only desync the replay mid-swing.
		pInput->m_Hook = src.m_Hook;
		if(src.m_Hook || src.m_TargetX != 0 || src.m_TargetY != 0)
		{
			SetMousePos(pGame, Dummy, vec2((float)src.m_TargetX, (float)src.m_TargetY));
		}

		pInput->m_PlayerFlags |= 1;
		cache.CurrentTick++;
	}
	else
	{
		// Cache exhausted, mark for recomputation
		// IMPORTANT: Clear hook/jump to prevent them leaking and getting stuck
		pInput->m_Hook = 0;
		pInput->m_Jump = 0;
		cache.Reset();
	}
}

// =========================================================
// DEBUG RENDERING — block plan path + guidance field
// =========================================================

void CBotNet::RenderPackage(int Dummy)
{
	if(Dummy < 0 || Dummy >= MAX_DUMMIES)
		return;

	const CHelpersPlan &cache = m_aDummies[Dummy].m_HelpersPlan;
	if(!cache.IsValid() || cache.vPath.size() < 2)
		return;

	// Render the planned physics path — fixed alpha, independent of trajectory settings
	Graphics()->TextureClear();

	const ColorRGBA HelpersColor = ColorRGBA(0.2f, 1.0f, 0.4f, 1.0f);
	const float PathAlpha = 0.8f;
	const float HalfWidth = 1.5f;

	{
		std::vector<IGraphics::CFreeformItem> vQuads;
		vQuads.reserve(cache.vPath.size() - 1);

		for(size_t i = 1; i < cache.vPath.size(); i++)
		{
			vec2 p0 = cache.vPath[i - 1];
			vec2 p1 = cache.vPath[i];
			vec2 Dir = normalize(p1 - p0);
			vec2 Perp = vec2(Dir.y, -Dir.x) * HalfWidth;

			vQuads.emplace_back(
				p0.x - Perp.x, p0.y - Perp.y,
				p0.x + Perp.x, p0.y + Perp.y,
				p1.x - Perp.x, p1.y - Perp.y,
				p1.x + Perp.x, p1.y + Perp.y);
		}

		Graphics()->QuadsBegin();
		for(size_t i = 0; i < vQuads.size(); i++)
		{
			float t = (float)(i + 1) / (float)cache.vPath.size();
			float Alpha = PathAlpha * (1.0f - t * 0.7f);
			Graphics()->SetColor(HelpersColor.r, HelpersColor.g, HelpersColor.b, Alpha);
			Graphics()->QuadsDrawFreeform(&vQuads[i], 1);
		}
		Graphics()->QuadsEnd();
	}
}

void CBotNet::RenderVectorField()
{
	if(!m_MapGridLoaded)
		return;
	if(!m_pfDist)
		return;

	CGameClient *pGame = GameClient();

	// Get camera position for viewport culling
	float CamX = pGame->m_Camera.m_Center.x;
	float CamY = pGame->m_Camera.m_Center.y;
	float CamW = pGame->m_Camera.m_Zoom * Graphics()->ScreenWidth() / 2.0f;
	float CamH = pGame->m_Camera.m_Zoom * Graphics()->ScreenHeight() / 2.0f;

	int minTX = pf_max(0, (int)((CamX - CamW) / 32.0f) - 1);
	int maxTX = pf_min(m_MapWidth - 1, (int)((CamX + CamW) / 32.0f) + 1);
	int minTY = pf_max(0, (int)((CamY - CamH) / 32.0f) - 1);
	int maxTY = pf_min(m_MapHeight - 1, (int)((CamY + CamH) / 32.0f) + 1);

	// Sample every 2 tiles for performance
	int step = 2;

	Graphics()->TextureClear();
	Graphics()->LinesBegin();

	for(int ty = minTY; ty <= maxTY; ty += step)
	{
		for(int tx = minTX; tx <= maxTX; tx += step)
		{
			int idx = ty * m_MapWidth + tx;
			if(m_pfDist[idx] >= 1e17f)
				continue;
			if(!IsTileWalkable(tx, ty))
				continue;

			float currentD = m_pfDist[idx];

			// Find the neighbor with the smallest distance (gradient direction)
			float bestDx = 0, bestDy = 0;
			float bestDist = currentD;
			int dr[] = {-1, 1, 0, 0, -1, -1, 1, 1};
			int dc[] = {0, 0, -1, 1, -1, 1, -1, 1};

			for(int d = 0; d < 8; d++)
			{
				int nr = ty + dr[d];
				int nc = tx + dc[d];
				if(nr < 0 || nc < 0 || nr >= m_MapHeight || nc >= m_MapWidth)
					continue;
				int nIdx = nr * m_MapWidth + nc;
				if(m_pfDist[nIdx] < bestDist)
				{
					bestDist = m_pfDist[nIdx];
					bestDx = (float)(nc - tx);
					bestDy = (float)(nr - ty);
				}
			}

			if(bestDx == 0 && bestDy == 0)
				continue;

			float len = sqrtf(bestDx * bestDx + bestDy * bestDy);
			if(len < 0.001f)
				continue;

			bestDx /= len;
			bestDy /= len;

			float cx = tx * 32.0f + 16.0f;
			float cy = ty * 32.0f + 16.0f;
			float arrowLen = 12.0f;

			vec2 start(cx, cy);
			vec2 end(cx + bestDx * arrowLen, cy + bestDy * arrowLen);

			// Color based on distance: close to target = green, far = yellow
			float maxVisDist = 100.0f;
			float ratio = pf_min(currentD / maxVisDist, 1.0f);
			Graphics()->SetColor(1.0f, 1.0f - ratio * 0.5f, 0.0f, 0.4f);
			IGraphics::CLineItem Line(start, end);
			Graphics()->LinesDraw(&Line, 1);
		}
	}

	Graphics()->LinesEnd();
}

// =========================================================
// REAL-TIME PATHFINDER — worker-thread DFS planner (always finds)
// =========================================================
// Single-branch rolling planner with real backtracking. Every plan tick is
// one DFS node: candidates are simulated over a short fixed lookahead and
// ranked by progress along the RT flow field. Death and forbidden zones
// reject a candidate outright; freeze contact and leaving the field are
// allowed as a last resort (huge penalty) — so a route exists on freeze-
// heavy maps too, even if it is slow. Zero/negative-progress moves commit
// while the stall counter is low (setup moves, lateral crawls around walls;
// net movement away from the stall anchor resets the counter); a long stall
// turns "no progress" into a dead end and the DFS pops committed ticks back
// to the last choice, bans the input chosen there and searches other
// branches. Unpublished tail ticks pop worker-locally; published ones are
// retracted through the mailbox (out-box pop, or one TruncateTo when the
// main thread already merged them — never touching played/playing ticks).
// Generated ticks go into the m_RtPfOut* mailbox and the MAIN thread
// commits them (UpdateRtPathfinder); the chain rolls continuously and
// re-anchors on demand.
// =========================================================

// Clone the base world and strip everything except the local character
// (same as the Pathfinder tab's setup: other players/entities removed so
// the plan stays deterministic).
static void RtPfStripWorld(CGameWorld *pWorld, int LocalID)
{
	for(int Type = 0; Type < CGameWorld::NUM_ENTTYPES; Type++)
	{
		if(Type == CGameWorld::ENTTYPE_CHARACTER)
			continue;
		std::vector<CEntity *> vRemove;
		for(CEntity *pEnt = pWorld->FindLast(Type); pEnt; pEnt = pEnt->TypePrev())
			vRemove.push_back(pEnt);
		// The copies are throwaway: delete them (the dtor unlinks from the
		// world), a bare RemoveEntity would orphan them and leak the snapshot.
		for(CEntity *pEnt : vRemove)
			delete pEnt;
	}
	for(int i = 0; i < MAX_CLIENTS; i++)
	{
		if(i == LocalID)
			continue;
		if(CCharacter *pChar = pWorld->GetCharacterById(i))
			delete pChar;
	}
}

// (Re)spawn the sim bot at cur state. Mirrors the tab's PfSimWorldBot:
// a dead character is replaced with a copy of the base one so the sim can
// continue after deaths in the planning world.
static CCharacter *RtPfEnsureBot(CGameWorld *pSim, CGameWorld *pBaseWorld, int LocalID)
{
	if(CCharacter *pBot = pSim->GetCharacterById(LocalID))
		return pBot;
	CCharacter *pBaseChar = pBaseWorld->GetCharacterById(LocalID);
	if(!pBaseChar)
		return nullptr;
	if(CCharacter *pDead = (CCharacter *)pSim->FindFirst(CGameWorld::ENTTYPE_CHARACTER))
		delete pDead;
	CCharacter *pCopy = new CCharacter(*pBaseChar);
	pCopy->m_pParent = pBaseChar;
	pBaseChar->m_pChild = pCopy;
	pSim->InsertEntity(pCopy);
	return pCopy;
}

// Write the planner state into the sim bot (mirror PfSpawnSimBot + JumpedTotal).
static CCharacter *RtPfPlaceBot(CGameWorld *pSim, CGameWorld *pBase, int LocalID,
	const CBotNet::PfAState &cur, int curFreeze, int Tick)
{
	CCharacter *pBot = RtPfEnsureBot(pSim, pBase, LocalID);
	if(!pBot)
		return nullptr;
	pBot = PfSpawnSimBot(pSim, LocalID, cur.Pos, cur.Vel,
		cur.HookState, cur.HookPos, cur.HookDir, cur.HookTick, curFreeze, cur.Jumped);
	if(!pBot)
		return nullptr;
	CCharacterCore c = pBot->GetCore();
	c.m_JumpedTotal = cur.JumpedTotal;
	pBot->SetCore(c);
	pSim->m_GameTick = Tick;
	return pBot;
}

// One committed plan tick, kept for backtracking. The chain is a stack:
// committing a tick pushes its step, a dead end pops steps down to the last
// CHOICE step, restores the state from it and bans the input chosen there
// (Tried) — the DFS escape from dead ends. Burn steps (freeze fast-forward
// ticks) are deterministic and carry no choice: a dead end pops straight
// through them to the choice below.
struct RtPfChainStep
{
	CBotNet::PfAState Prev;
	int PrevFreeze;
	int PrevStall;
	vec2 PrevStallAnchor;
	bool Burn;
	std::vector<CNetObj_PlayerInput> Tried;
};

// Tail hook segment: the chunk-relative index is resolved on publish.
struct RtPfTailSeg
{
	vec2 TeePos;
	vec2 HookPos;
	int Idx;
};

void CBotNet::RtPfThreadWorker()
{
	const bool SharedSearch = m_RtPfAStar.Run.Algorithm <= 3;
	CGameWorld *pBaseWorld = SharedSearch ? m_RtPfAStar.BaseWorld.get() : m_RtPfBaseWorld;
	int LocalID = m_RtPfLocalID;
	if(!pBaseWorld || LocalID < 0)
	{
		m_RtPfThreadRunning.store(false);
		return;
	}

	// Worker owns the sim world for the whole run; RtPfThreadStop joins the
	// thread on the main thread BEFORE deleting it, so plain new/delete is safe.
	if(SharedSearch)
	{
		// Shared Pathfinder only simulates the local tee. Strip this
		// isolated snapshot once, not after copying every entity per slice.
		RtPfStripWorld(pBaseWorld, LocalID);
	}
	else
	{
		delete m_RtPfSimWorld;
		m_RtPfSimWorld = new CGameWorld();
		m_RtPfSimWorld->CopyWorld(pBaseWorld);
		RtPfStripWorld(m_RtPfSimWorld, LocalID);
	}
	CCollision *pColl = pBaseWorld->Collision();
	if(!pColl)
	{
		dbg_msg("rtpathfinder", "worker: no collision in sim world");
		m_RtPfThreadRunning.store(false);
		return;
	}

	const std::vector<vec2> *pFinishes = SharedSearch ? &m_RtPfAStar.GoalTiles : &RtPfActiveFinishTiles();
	const int InitialMode = m_RtPfRunMode;
	if(pFinishes->empty() && InitialMode == 0)
	{
		dbg_msg("rtpathfinder", "worker: no finish tiles");
		m_RtPfThreadRunning.store(false);
		return;
	}

	float hookLength = 380.0f;
	if(CCharacter *pBaseChar = pBaseWorld->GetCharacterById(LocalID))
	{
		float hl = pBaseChar->GetCore().m_Tuning.m_HookLength;
		if(hl > 1.0f && hl < 10000.0f)
			hookLength = hl;
	}

	// Planner state at the plan's end. The worker NEVER writes the shared
	// plan/playback variables — it only GENERATES path data into the
	// m_RtPfOut* mailbox; the main thread commits it (UpdateRtPathfinder).
	PfAState cur;
	mem_zero(&cur, sizeof(cur));
	int curFreeze = 0;
	int simTick = pBaseWorld->GameTick();
	bool stateValid = false;
	std::vector<RtPfChainStep> vChain; // committed ticks, for backtracking
	std::vector<CNetObj_PlayerInput> vTried; // inputs already tried at the tick being generated
	std::vector<CNetObj_PlayerInput> vTail; // committed but not yet published ticks
	std::vector<vec2> vTailPath;
	std::vector<RtPfTailSeg> vTailSegs;
	std::vector<CNetObj_PlayerInput> qPlan; // queued ticks of the current sequence
	int stallStreak = 0; // consecutive committed ticks without progress
	vec2 stallAnchor(0, 0); // where the current stall began

	// Planner tuning
	const int TailMax = 48;    // stalled ticks held unpublished before the tail flushes
	const int StallLimit = 24; // stalled ticks tolerated before the DFS escape kicks in
	const int ChainMax = 512;  // rollback stack cap (only the back is ever popped)

	// guidance mode for the current plan (recomputed at every re-anchor):
	// when the tile field cannot see the anchor — the tab's grid-unreachable
	// case (A* falls back to the air-distance heuristic; hook-only routes and
	// freeze separators blind the tile BFS) — scoring falls back to
	// straight-line air distance so the planner still drives to the finish
	// like the tab does.
	bool guideAir = false;

	// Target point mode: the planner follows a world-space point (the mouse
	// cursor or another player) instead of the finish flow field.
	bool targetPointMode = false;
	vec2 targetPoint(0, 0);
	float targetStandRadius = 0.0f;

	// distance guidance for scoring: the RT flow field (field mode) or
	// straight-line distance to the nearest finish scaled like the tab's air
	// heuristic (air mode).
	auto fieldDist = [&](const vec2 &pos) -> float {
		if(targetPointMode)
			return std::max(distance(pos, targetPoint) - targetStandRadius, 0.0f) / 16.0f;
		if(guideAir)
		{
			float bestAir = 1e18f;
			for(const vec2 &fp : *pFinishes)
			{
				float dx = pos.x - fp.x;
				float dy = pos.y - fp.y;
				float d = sqrtf(dx * dx + dy * dy);
				if(d < bestAir)
					bestAir = d;
			}
			return (bestAir < 1e18f) ? bestAir / 16.0f : 1e18f;
		}
		if(!m_RtPfFlowField || m_MapWidth <= 0 || m_MapHeight <= 0)
			return 0.0f;
		int tx = pf_clamp((int)(pos.x / 32.0f), 0, m_MapWidth - 1);
		int ty = pf_clamp((int)(pos.y / 32.0f), 0, m_MapHeight - 1);
		return m_RtPfFlowField[ty * m_MapWidth + tx];
	};

	// Flush the unpublished tail into the mailbox. Dropped silently when a
	// re-anchor arrived meanwhile — the fresh root rebuilds everything.
	auto fnFlushTail = [&]() {
		if(vTail.empty())
			return;
		{
			std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
			if(!m_RtPfRebuildPending.load(std::memory_order_relaxed))
			{
				const int Base = (int)m_RtPfOutInputs.size();
				m_RtPfOutInputs.insert(m_RtPfOutInputs.end(), vTail.begin(), vTail.end());
				m_RtPfOutPath.insert(m_RtPfOutPath.end(), vTailPath.begin(), vTailPath.end());
				for(const RtPfTailSeg &Seg : vTailSegs)
					m_RtPfOutSegs.push_back({Seg.TeePos, Seg.HookPos, Base + Seg.Idx});
				m_RtPfOutValid = true;
			}
		}
		vTail.clear();
		vTailPath.clear();
		vTailSegs.clear();
	};

	// Algorithms 0-3 run the SAME search the offline Pathfinder tab runs
	// (PfRunSearch: identical A*/Beam/RHEA/BMCTS, chunk ladder, near-finish
	// greedy walk, windowed polish). RT only adds a publisher: the verified
	// plan is streamed into the mailbox while the Future Buffer Limit allows
	// it. No slice horizon, no deadline, no partial-goal substitute — the
	// search sees exactly what the offline search sees.
	if(SharedSearch)
	{
		auto &Run = m_RtPfAStar.Run;
		const int BufferLimit = m_RtPfBufferLimit;
		const int InitialChunk = Run.ChunkSize;
		std::vector<CNetObj_PlayerInput> vPlan; // verified inputs from the root
		std::vector<vec2> vPlanPath;            // path[0] = root, path[m+1] = after tick m
		std::vector<PfHookSeg> vPlanSegs;
		size_t PlanIdx = 0;
		size_t SegCursor = 0;
		size_t SegPathCursor = 1; // plan path index where the next hook seg may sit
		bool PlanReady = false;
		int PlanStart = 0;            // first verified tick to publish (already played)
		bool TruncatePending = false; // replace the live-prefix tail on the first chunk

		// Target modes guide the search with a point flow field; finish modes
		// keep the RT flow field built by the main thread.
		std::vector<float> vPointFlow;
		vec2 PointFlowTarget(0.0f, 0.0f);
		auto fnUpdatePointFlow = [&]() {
			if(Run.TargetValid && Run.pFlowField && !vPointFlow.empty() &&
				Run.pFlowField == vPointFlow.data() && PointFlowTarget == Run.TargetPoint)
				return;
			Run.pFlowField = nullptr;
			const int W = Run.MapWidth;
			const int H = Run.MapHeight;
			if(!Run.TargetValid || W <= 0 || H <= 0)
				return;
			auto fnWalkable = [&](int X, int Y) {
				const int Idx = Y * W + X;
				const int Tile = pColl->GetTileIndex(Idx);
				const int Front = pColl->GetFrontTileIndex(Idx);
				return (!Run.pForbiddenGrid || !Run.pForbiddenGrid[Idx]) &&
					Tile != TILE_SOLID && Tile != TILE_NOHOOK && Tile != TILE_DEATH && Front != TILE_DEATH;
			};
			auto fnFreeze = [&](int X, int Y) {
				const int Idx = Y * W + X;
				const int Tile = pColl->GetTileIndex(Idx);
				const int Front = pColl->GetFrontTileIndex(Idx);
				return Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE ||
					Front == TILE_FREEZE || Front == TILE_DFREEZE || Front == TILE_LFREEZE;
			};
			const vec2 Target = Run.TargetPoint;
			const float Radius = Run.GoalRadius;
			const int X0 = pf_clamp((int)floorf((Target.x - Radius) / 32.0f), 0, W - 1);
			const int Y0 = pf_clamp((int)floorf((Target.y - Radius) / 32.0f), 0, H - 1);
			const int X1 = pf_clamp((int)floorf((Target.x + Radius) / 32.0f), 0, W - 1);
			const int Y1 = pf_clamp((int)floorf((Target.y + Radius) / 32.0f), 0, H - 1);
			std::vector<std::pair<int, int>> vSources;
			for(int Y = Y0; Y <= Y1; ++Y)
				for(int X = X0; X <= X1; ++X)
				{
					const vec2 Nearest(std::clamp(Target.x, X * 32.0f, (X + 1) * 32.0f),
						std::clamp(Target.y, Y * 32.0f, (Y + 1) * 32.0f));
					if(distance(Target, Nearest) <= Radius && fnWalkable(X, Y) && (Run.FreezeSupport || !fnFreeze(X, Y)))
						vSources.emplace_back(X, Y);
				}
			if(vSources.empty())
				return;
			vPointFlow.resize((size_t)W * H);
			auto fnCancelled = [&] {
				return m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
					m_RtPfRebuildPending.load(std::memory_order_relaxed);
			};
			PfBfsFill(vPointFlow.data(), W, H, vSources, fnWalkable, fnFreeze, Run.FreezeSupport != 0, nullptr, fnCancelled);
			if(fnCancelled())
				return;
			PointFlowTarget = Target;
			Run.pFlowField = vPointFlow.data();
		};
		auto fnMarkSearchDone = [&]() {
			std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
			if(!m_RtPfRebuildPending.load(std::memory_order_relaxed))
				m_RtPfSearchDone.store(true, std::memory_order_relaxed);
		};
		while(!m_RtPfThreadCancel.load(std::memory_order_relaxed))
		{
			bool Reanchor = false;
			{
				std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
				if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
				{
					m_RtPfRebuildPending.store(false, std::memory_order_relaxed);
					Reanchor = true;
				}
			}
			if(Reanchor)
			{
				PlanReady = false;
				vPlan.clear();
				vPlanPath.clear();
				vPlanSegs.clear();
				PlanIdx = 0;
				SegCursor = 0;
				SegPathCursor = 1;
				PlanStart = 0;
				TruncatePending = false;
				{
					// drop the previous root's live preview
					std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
					m_RtPfPreviewPath.clear();
				}
				cur = m_RtPfRebuildCore;
				curFreeze = m_RtPfRebuildFreeze;
				simTick = m_RtPfAnchorTick;
				Run.TargetPoint = m_RtPfTargetPoint;
				Run.TargetValid = InitialMode != 0 && m_RtPfTargetValid;
				if(InitialMode != 0)
					fnUpdatePointFlow();
				if(InitialMode != 0 && !Run.TargetValid)
					continue;
				Run.RootCore = cur;
				Run.RootFreeze = curFreeze;
				Run.RootJumpedTotal = cur.JumpedTotal;
				Run.SimStartTick = simTick;
				Run.GoalIdx = -1;
				Run.ChunkSize = InitialChunk;
				PfChunkResult Refined;
				const bool Found = PfRunSearch(Run, Refined);
				if(m_RtPfThreadCancel.load(std::memory_order_relaxed))
					break;
				if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
					continue; // a fresh root arrived while the search ran
				if(!Found || Run.GoalIdx < 0)
				{
					fnMarkSearchDone();
					dbg_msg("rtpathfinder", "RT search found no path from the current root");
					continue;
				}
				if(!Refined.inputs.empty())
				{
					vPlan = std::move(Refined.inputs);
					vPlanPath = std::move(Refined.traj);
					vPlanSegs = std::move(Refined.hookSegs);
				}
				else
				{
					// Same reconstruction the offline Pathfinder tab runs
					// (PfAStarReconstruct): chunk edges carry their stored
					// per-tick trajectory, 1-tick edges become exact chords,
					// frozen fast-forwards carry their cached inputs.
					PfBuildNodeInputs(*Run.pSearch, Run.GoalIdx, vPlan);
					PfBuildNodePath(*Run.pSearch, Run.GoalIdx, vPlanPath, vPlanSegs);
				}
				if(vPlan.empty())
				{
					fnMarkSearchDone();
					dbg_msg("rtpathfinder", "RT search produced no playable inputs");
					continue;
				}
				if(vPlanPath.size() != vPlan.size() + 1)
				{
					// Defensive: playback and reconstruct index the path per
					// input, so never publish a misaligned plan.
					const size_t n = pf_min(vPlan.size(), vPlanPath.empty() ? (size_t)0 : vPlanPath.size() - 1);
					if(n == 0)
					{
						fnMarkSearchDone();
						dbg_msg("rtpathfinder", "RT plan path is not aligned with its inputs");
						continue;
					}
					vPlan.resize(n);
					vPlanPath.resize(n + 1);
				}
				// The live prefix may already be on the tee: publish the
				// verified plan from the played tick on, replacing the
				// unplayed tail with the verified one.
				{
					std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
					PlanStart = pf_clamp(m_RtPfPlayIdx, 0, (int)vPlan.size());
					bool Matches = true;
					for(int i = 0; i < PlanStart && i < (int)m_RtPfInputs.size(); i++)
					{
						const CNetObj_PlayerInput &A = m_RtPfInputs[i];
						const CNetObj_PlayerInput &B = vPlan[i];
						if(A.m_Direction != B.m_Direction || A.m_Jump != B.m_Jump || A.m_Hook != B.m_Hook ||
							A.m_TargetX != B.m_TargetX || A.m_TargetY != B.m_TargetY)
						{
							Matches = false;
							break;
						}
					}
					if(!Matches)
						PlanStart = -1;
				}
				if(PlanStart < 0)
				{
					// The tee already took another branch: let it finish, the
					// underrun path re-anchors at the live position.
					fnMarkSearchDone();
					continue;
				}
				PlanIdx = (size_t)PlanStart;
				TruncatePending = PlanStart > 0;
				PlanReady = true;
				dbg_msg("rtpathfinder", "plan ready: %d ticks (algorithm %d, chunk %d)",
					(int)vPlan.size(), Run.Algorithm, Run.ChunkSize);
				continue;
			}

			if(!PlanReady)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				continue;
			}

			int Occupancy = 0;
			bool Truncating = false;
			bool PlanAbort = false;
			{
				std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
				if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
					continue;
				if(TruncatePending)
				{
					// The tee may have played a few more live-prefix ticks while
					// the search was finishing. Continue only when they agree
					// with the verified plan; otherwise the branches diverged.
					const int NowPlayed = pf_clamp(m_RtPfPlayIdx, 0, (int)vPlan.size());
					bool Agree = true;
					const int CmpTo = pf_min(NowPlayed, (int)m_RtPfInputs.size());
					for(int i = PlanStart; i < CmpTo; i++)
					{
						const CNetObj_PlayerInput &A = m_RtPfInputs[i];
						const CNetObj_PlayerInput &B = vPlan[i];
						if(A.m_Direction != B.m_Direction || A.m_Jump != B.m_Jump || A.m_Hook != B.m_Hook ||
							A.m_TargetX != B.m_TargetX || A.m_TargetY != B.m_TargetY)
						{
							Agree = false;
							break;
						}
					}
					if(!Agree)
					{
						m_RtPfOutInputs.clear();
						m_RtPfOutPath.clear();
						m_RtPfOutSegs.clear();
						m_RtPfOutValid = false;
						m_RtPfOutTruncateTo = -1;
						PlanAbort = true;
					}
					else
					{
						PlanStart = NowPlayed;
						PlanIdx = (size_t)PlanStart;
						m_RtPfOutTruncateTo = PlanStart;
						Truncating = true;
					}
					TruncatePending = false;
				}
				Occupancy = (int)m_RtPfInputs.size() - m_RtPfPlayIdx + (int)m_RtPfOutInputs.size();
				if(Truncating)
					Occupancy = (int)m_RtPfOutInputs.size(); // the unplayed tail is replaced
			}
			if(PlanAbort)
			{
				// Let the tee finish its prefix; the underrun path re-anchors.
				fnMarkSearchDone();
				PlanReady = false;
				continue;
			}
			if(Occupancy < 0)
				Occupancy = 0;
			const int Left = (int)vPlan.size() - (int)PlanIdx;
			if(Left <= 0)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				continue;
			}
			const int Space = BufferLimit > 0 ? BufferLimit - Occupancy : Left;
			if(Space <= 0)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
				continue;
			}
			const int N = pf_min(Space, Left);
			{
				std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
				if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
					continue;
				const int Base = (int)m_RtPfOutInputs.size();
				m_RtPfOutInputs.insert(m_RtPfOutInputs.end(), vPlan.begin() + PlanIdx, vPlan.begin() + PlanIdx + N);
				m_RtPfOutPath.insert(m_RtPfOutPath.end(), vPlanPath.begin() + PlanIdx + 1, vPlanPath.begin() + PlanIdx + N + 1);
				// Hook segments are ordered along the plan; map each one to
				// the plan tick that reaches its tee position. The cursor
				// keeps duplicate tee positions (hook fire while standing)
				// monotonic across slices.
				while(SegCursor < vPlanSegs.size())
				{
					int PathIdx = -1;
					const int SearchFrom = pf_max(pf_max(1, (int)PlanIdx), (int)SegPathCursor);
					for(int I = SearchFrom; I <= (int)PlanIdx + N; I++)
					{
						if(vPlanPath[I] == vPlanSegs[SegCursor].teePos)
						{
							PathIdx = I;
							break;
						}
					}
					if(PathIdx < 0)
						break;
					m_RtPfOutSegs.push_back({vPlanSegs[SegCursor].teePos, vPlanSegs[SegCursor].hookPos,
						Base + (PathIdx - 1 - (int)PlanIdx)});
					SegPathCursor = (size_t)PathIdx + 1;
					SegCursor++;
				}
				m_RtPfOutValid = true;
			}
			PlanIdx += N;
			if(PlanIdx >= vPlan.size())
			{
				// The whole verified plan is in the buffer. Nothing more to
				// publish until the tee consumes it or a rebuild re-anchors.
				std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
				if(!m_RtPfRebuildPending.load(std::memory_order_relaxed))
					m_RtPfSearchDone.store(true, std::memory_order_relaxed);
			}
		}
		m_RtPfThreadRunning.store(false);
		return;
	}

	// DFS escape from a dead end: undo committed ticks down to the last
	// choice step, restore the state from it and return (vTried then bans
	// the input that was chosen there). Tail ticks pop worker-locally;
	// published ones are retracted under the mutex — an out-box pop, or one
	// TruncateTo when the main thread already merged them into the plan
	// (never touching played/playing ticks). False = nothing left to undo.
	auto fnDeadEnd = [&]() -> bool {
		while(!vTail.empty())
		{
			RtPfChainStep Step = std::move(vChain.back());
			vChain.pop_back();
			vTail.pop_back();
			vTailPath.pop_back();
			if(!vTailSegs.empty() && vTailSegs.back().Idx == (int)vTail.size())
				vTailSegs.pop_back();
			simTick--;
			if(!Step.Burn)
			{
				cur = Step.Prev;
				curFreeze = Step.PrevFreeze;
				stallStreak = Step.PrevStall;
				stallAnchor = Step.PrevStallAnchor;
				vTried = std::move(Step.Tried);
				return true;
			}
		}
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		if(!vChain.empty())
		{
			int Run = 0; // trailing deterministic burn steps under the choice
			while(Run < (int)vChain.size() && vChain[vChain.size() - 1 - Run].Burn)
				Run++;
			if(Run >= (int)vChain.size())
				return false; // only burn steps left — no choice to restore
			const int Retract = Run + 1; // burns + the choice tick
			const int OutSize = (int)m_RtPfOutInputs.size();
			if(OutSize >= Retract)
			{
				// the whole run is still pending in the out-box: shrink it here
				m_RtPfOutInputs.resize(OutSize - Retract);
				m_RtPfOutPath.resize((int)m_RtPfOutPath.size() - Retract);
				for(int i = (int)m_RtPfOutSegs.size() - 1; i >= 0; i--)
				{
					if(m_RtPfOutSegs[i].tick >= OutSize - Retract)
						m_RtPfOutSegs.erase(m_RtPfOutSegs.begin() + i);
				}
				m_RtPfOutValid = true;
			}
			else
			{
				// part (or all) of the run is already merged into the plan:
				// retract the merged part with one truncation
				const int Keep = (int)m_RtPfInputs.size() - (Retract - OutSize);
				if(m_RtPfOutTruncateTo >= 0 || Keep < m_RtPfPlayIdx + 2)
					return false; // the tick is playing/played — cannot undo
				if(OutSize > 0)
				{
					// every pending tick belongs to the run — drop them all
					m_RtPfOutInputs.clear();
					m_RtPfOutPath.clear();
					m_RtPfOutSegs.clear();
				}
				m_RtPfOutTruncateTo = Keep;
				m_RtPfOutValid = true;
			}
			RtPfChainStep Step = std::move(vChain[vChain.size() - 1 - Run]);
			vChain.resize((int)vChain.size() - Retract);
			simTick -= Retract;
			cur = Step.Prev;
			curFreeze = Step.PrevFreeze;
			stallStreak = Step.PrevStall;
			stallAnchor = Step.PrevStallAnchor;
			vTried = std::move(Step.Tried);
			return true;
		}
		return false;
	};

	while(!m_RtPfThreadCancel.load(std::memory_order_relaxed))
	{
		int futureTicks = g_Config.m_KxRtPfFutureLimit ? pf_clamp(g_Config.m_KxRtPfFutureTicks, 1, 300) : 4096; // uncapped by UI; worker still yields at its internal safety ceiling
		bool reanchor = false;
		int unplayed = 0;
		{
			std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
			if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
			{
				m_RtPfRebuildPending.store(false, std::memory_order_relaxed);
				reanchor = true;
				cur = m_RtPfRebuildCore;
				curFreeze = m_RtPfRebuildFreeze;
				simTick = m_RtPfAnchorTick; // keep the sim's absolute tick aligned with the live one
			}
			unplayed = (int)m_RtPfInputs.size() - m_RtPfPlayIdx + (int)m_RtPfOutInputs.size() + (int)qPlan.size();
		}
		if(unplayed < 0)
			unplayed = 0;

		// ── Re-anchor at a new root (run start / reconstruct): the main
		// thread already cleared the plan. Reset the chain and, when the
		// tee is frozen, burn the freeze with empty inputs (same trick as
		// the A* frozen-node expansion) and hand those ticks over first.
		if(reanchor)
		{
			stateValid = true;
			vChain.clear();
			vTried.clear();
			vTail.clear();
			vTailPath.clear();
			vTailSegs.clear();
			qPlan.clear();
			stallStreak = 0;
			stallAnchor = cur.Pos;
			// guidance mode for this plan: air-distance fallback when the tile
			// field cannot see the anchor (the tab's grid-unreachable case)
			if(m_RtPfFlowField && m_MapWidth > 0 && m_MapHeight > 0)
			{
				int gx = pf_clamp((int)(cur.Pos.x / 32.0f), 0, m_MapWidth - 1);
				int gy = pf_clamp((int)(cur.Pos.y / 32.0f), 0, m_MapHeight - 1);
				guideAir = m_RtPfFlowField[gy * m_MapWidth + gx] >= 1e17f;
			}
			else
				guideAir = true;
			std::vector<CNetObj_PlayerInput> vFF;
			std::vector<vec2> vFFPath;
			if(curFreeze > 0)
			{
				CCharacter *pBot = RtPfPlaceBot(m_RtPfSimWorld, m_RtPfBaseWorld, LocalID, cur, curFreeze, simTick);
				if(!pBot)
				{
					stateValid = false;
				}
				else
				{
					// Tick-by-tick sim (like ComputeHelpersPath) — freeze countdown
					// with a clear hook state; death inside freeze just ends the FF.
					vec2 prevPos = cur.Pos;
					int used = 0;
					for(int t = 0; t < curFreeze; t++)
					{
						CNetObj_PlayerInput ff;
						mem_zero(&ff, sizeof(CNetObj_PlayerInput));
						ff.m_TargetY = -1;
						pBot->OnDirectInput(&ff);
						m_RtPfSimWorld->m_GameTick = simTick + t + 1;
						pBot->OnPredictedInput(&ff);
						m_RtPfSimWorld->Tick();
						if(!m_RtPfSimWorld->GetCharacterById(LocalID))
							break;
						if(pBot->m_FreezeTime <= 0)
							PfCheckFreeze(m_RtPfSimWorld, pBot, prevPos, pBot->m_Pos);
						prevPos = pBot->m_Pos;
						vFF.push_back(ff);
						vFFPath.push_back(pBot->m_Pos);
						used++;
						if(pBot->m_FreezeTime <= 0)
							break; // unfrozen — plan from here
					}
					if(m_RtPfSimWorld->GetCharacterById(LocalID) && used > 0)
					{
						CCharacterCore c = pBot->GetCore();
						cur.Pos = c.m_Pos;
						cur.Vel = c.m_Vel;
						cur.HookState = c.m_HookState;
						cur.HookPos = c.m_HookPos;
						cur.HookDir = c.m_HookDir;
						cur.HookTick = c.m_HookTick;
						cur.Jumped = c.m_Jumped;
						cur.JumpedTotal = c.m_JumpedTotal;
						curFreeze = pBot->m_FreezeTime;
						simTick += used;
					}
				}
			}
			if(stateValid && !vFF.empty())
			{
				std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
				if(!m_RtPfRebuildPending.load(std::memory_order_relaxed))
				{
					m_RtPfOutInputs.insert(m_RtPfOutInputs.end(), vFF.begin(), vFF.end());
					m_RtPfOutPath.insert(m_RtPfOutPath.end(), vFFPath.begin(), vFFPath.end());
					m_RtPfOutValid = true;
				}
			}
			continue; // resample the pacing state before generating the next tick
		}

		if(!stateValid)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
			continue;
		}

		// ── Keep the unplayed tail at Future-Ticks length.
		if(unplayed >= futureTicks)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
			continue;
		}

		// ── Goal: the plan reached a finish tile — nothing left to generate.
		// The committed tail still plays out; the main thread stops the run
		// when the LIVE tee arrives at a finish.
		if(g_Config.m_KxRtPfMode == 0 && RtPfIsAtFinishPos(cur.Pos))
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			continue;
		}

		// ── Frozen: burn the freeze with deterministic empty-input ticks ──
		// One burn tick per iteration; the tail flushes eagerly so the frozen
		// tee keeps ticking. Death inside freeze stops the plan — the main
		// thread's reconstruct re-anchors after the respawn.
		if(curFreeze > 0)
		{
			CCharacter *pBot = RtPfPlaceBot(m_RtPfSimWorld, m_RtPfBaseWorld, LocalID, cur, curFreeze, simTick);
			if(!pBot)
			{
				stateValid = false;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
				continue;
			}
			CNetObj_PlayerInput ff;
			mem_zero(&ff, sizeof(CNetObj_PlayerInput));
			ff.m_TargetY = -1;
			pBot->OnDirectInput(&ff);
			m_RtPfSimWorld->m_GameTick = simTick + 1;
			pBot->OnPredictedInput(&ff);
			m_RtPfSimWorld->Tick();
			if(!m_RtPfSimWorld->GetCharacterById(LocalID))
			{
				stateValid = false;
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
				continue;
			}
			RtPfChainStep Step;
			Step.Prev = cur;
			Step.PrevFreeze = curFreeze;
			Step.PrevStall = stallStreak;
			Step.PrevStallAnchor = stallAnchor;
			Step.Burn = true;
			Step.Tried.push_back(ff);
			CCharacterCore c = pBot->GetCore();
			cur.Pos = c.m_Pos;
			cur.Vel = c.m_Vel;
			cur.HookState = c.m_HookState;
			cur.HookPos = c.m_HookPos;
			cur.HookDir = c.m_HookDir;
			cur.HookTick = c.m_HookTick;
			cur.Jumped = c.m_Jumped;
			cur.JumpedTotal = c.m_JumpedTotal;
			curFreeze = pBot->m_FreezeTime;
			if(curFreeze <= 0)
			{
				stallStreak = 0; // freeze is dead time — do not let the old stall cascade
				stallAnchor = cur.Pos;
			}
			simTick++;
			vTail.push_back(ff);
			vTailPath.push_back(cur.Pos);
			vChain.push_back(std::move(Step));
			if((int)vChain.size() > ChainMax)
				vChain.erase(vChain.begin());
			fnFlushTail(); // burn ticks stream at once — the frozen tee must keep ticking
			continue;
		}

		// ── Choose the next plan tick: evaluate every candidate over the fixed
		// lookahead and take the best-ranked survivor. Death and forbidden
		// zones reject outright; freeze contact and leaving the field are
		// allowed as a last resort (huge penalties), so a route exists even on
		// freeze-heavy maps. Clean candidates need no progress while the stall
		// counter is low (setup moves, lateral crawls — net movement away from
		// the stall anchor resets it); a stalled-out tick is a dead end and the
		// DFS backtrack explores other branches.
		const int TargetMode = pf_clamp(g_Config.m_KxRtPfMode, 0, 3);
		targetPointMode = false;
		targetStandRadius = (TargetMode == 2 || TargetMode == 3) ? (float)g_Config.m_KxRtPfStandRadius : 0.0f;
		if(TargetMode != 0)
		{
			std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
			targetPoint = m_RtPfTargetValid ? m_RtPfTargetPoint : cur.Pos;
			targetPointMode = true;
			if(TargetMode == 2 && !m_RtPfTargetValid)
			{
				targetStandRadius = 0.0f;
			}
		}
		CCharacter *pBot = RtPfPlaceBot(m_RtPfSimWorld, m_RtPfBaseWorld, LocalID, cur, curFreeze, simTick);
		if(!pBot)
		{
			stateValid = false;
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
			continue;
		}

		CNetObj_PlayerInput aCands[128];
		int nCands = 0;
		bool singleTick = false;
		const bool AtPointGoal = targetPointMode && distance(cur.Pos, targetPoint) <= targetStandRadius;
		if(AtPointGoal)
		{
			qPlan.clear();
			mem_zero(&aCands[0], sizeof(aCands[0]));
			aCands[0].m_Direction = cur.Vel.x > 0.5f ? -1 : cur.Vel.x < -0.5f ? 1 : 0;
			const vec2 Aim = targetPoint - cur.Pos;
			aCands[0].m_TargetX = (int)Aim.x;
			aCands[0].m_TargetY = (int)Aim.y;
			nCands = 1;
			singleTick = true;
		}
		else if(!qPlan.empty())
		{
			aCands[0] = qPlan.front();
			qPlan.erase(qPlan.begin());
			nCands = 1;
			singleTick = true;
		}
		else
		{
			// Generate a population of guided movement sequences, simulate each
			// from the current state and queue the best one for replay.
			const int Population = pf_clamp(g_Config.m_KxRtPfPopulation, 128, 8192);
			const int Depth = pf_clamp(g_Config.m_KxRtPfDepth, 5, 50);
			const int Sequence = pf_clamp(g_Config.m_KxRtPfSequence, 1, 20);
			uint64_t rng = (uint64_t)simTick * 0x9E3779B97F4A7C15ull + (uint64_t)(uint32_t)LocalID;
			auto rnd = [&]() -> uint64_t {
				rng ^= rng << 13;
				rng ^= rng >> 7;
				rng ^= rng << 17;
				return rng;
			};
			auto unit = [&]() -> float { return (float)(rnd() >> 40) * (1.0f / 16777216.0f); };
			auto rndInt = [&](int n) -> int { return n > 0 ? (int)(rnd() % (uint64_t)n) : 0; };
			auto guideDir = [&](vec2 Pos) -> vec2 {
				if(targetPointMode)
				{
					const vec2 Delta = targetPoint - Pos;
					return length(Delta) > targetStandRadius ? normalize(Delta) : vec2(0, 0);
				}
				if(guideAir)
				{
					vec2 Best = vec2(0, 0);
					float BestDist = 1e18f;
					for(const vec2 &fp : *pFinishes)
					{
						const float d = distance(Pos, fp);
						if(d < BestDist)
						{
							BestDist = d;
							Best = fp;
						}
					}
					return BestDist < 1e18f && BestDist > 0.01f ? normalize(Best - Pos) : vec2(0, 0);
				}
				if(!m_RtPfFlowField || m_MapWidth <= 1 || m_MapHeight <= 1)
					return vec2(0, 0);
				const int tx = pf_clamp((int)(Pos.x / 32.0f), 1, m_MapWidth - 2);
				const int ty = pf_clamp((int)(Pos.y / 32.0f), 1, m_MapHeight - 2);
				const float dx = m_RtPfFlowField[ty * m_MapWidth + tx + 1] - m_RtPfFlowField[ty * m_MapWidth + tx - 1];
				const float dy = m_RtPfFlowField[(ty + 1) * m_MapWidth + tx] - m_RtPfFlowField[(ty - 1) * m_MapWidth + tx];
				const vec2 Grad(dx, dy);
				return length(Grad) > 0.0001f ? -normalize(Grad) : vec2(0, 0);
			};
			const float StartDist = fieldDist(cur.Pos);
			float BestSeqScore = -1e9f;
			bool BestSeqSafe = false;
			std::vector<CNetObj_PlayerInput> vBestSeq;
			const auto SearchStart = std::chrono::steady_clock::now();
			const int ConfiguredBudgetMs = pf_clamp(g_Config.m_KxRtPfBudgetMs, 0, 50);
			const int Perf = pf_clamp(g_Config.m_KxRtPfPerf, 1, 100);
			const int BudgetMs = ConfiguredBudgetMs == 0 ? 0 :
				std::max(1, ConfiguredBudgetMs * Perf / 100);
			for(int pi = 0; pi < Population; ++pi)
			{
				if(BudgetMs > 0 && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - SearchStart).count() >= BudgetMs)
					break;
				std::vector<CNetObj_PlayerInput> vSeq;
				vSeq.reserve(Depth);
				vec2 SimPos = cur.Pos;
				const vec2 SimVel = cur.Vel;
				CNetObj_PlayerInput In;
				mem_zero(&In, sizeof(In));
				const bool Guided = (pi & 1) == 0;
				for(int t = 0; t < Depth; ++t)
				{
					if(Guided)
					{
						const vec2 Dir = guideDir(SimPos);
						In.m_TargetX = (int)(Dir.x * 500.0f);
						In.m_TargetY = (int)(Dir.y * 500.0f);
						In.m_Direction = unit() < 0.8f ? (Dir.x < -0.1f ? -1 : (Dir.x > 0.1f ? 1 : 0)) : rndInt(3) - 1;
						In.m_Jump = (Dir.y < -0.5f && unit() < 0.5f) ? 1 : (unit() < 0.1f ? (int)(rnd() >> 63) : 0);
						if(unit() < 0.5f)
							In.m_Hook = (int)(rnd() >> 63);
					}
					else if(t % 3 == 0)
					{
						In.m_Direction = rndInt(3) - 1;
						In.m_Hook = (int)(rnd() >> 63);
						In.m_Jump = (int)(rnd() >> 63);
						const float Frac = unit();
						const float Angle = (Frac + Frac) * pi;
						In.m_TargetX = (int)(cosf(Angle) * 500.0f);
						In.m_TargetY = (int)(sinf(Angle) * 500.0f);
					}
					In.m_Fire = 0;
					vSeq.push_back(In);
					SimPos += SimVel * 0.02f;
				}
				bool Banned = false;
				for(const CNetObj_PlayerInput &banned : vTried)
				{
					if(banned.m_Direction == vSeq[0].m_Direction && banned.m_Jump == vSeq[0].m_Jump &&
						banned.m_Hook == vSeq[0].m_Hook && banned.m_TargetX == vSeq[0].m_TargetX &&
						banned.m_TargetY == vSeq[0].m_TargetY)
					{
						Banned = true;
						break;
					}
				}
				if(Banned)
					continue;
				pBot = RtPfPlaceBot(m_RtPfSimWorld, m_RtPfBaseWorld, LocalID, cur, curFreeze, simTick);
				if(!pBot)
					break;
				vec2 PrevPos = cur.Pos;
				bool Died = false;
				int FreezeTicks = 0;
				float AlignPenalty = 0.0f;
				for(int t = 0; t < Depth; ++t)
				{
					const CNetObj_PlayerInput &in = vSeq[t];
					pBot->OnDirectInput(&in);
					m_RtPfSimWorld->m_GameTick = simTick + t + 1;
					pBot->OnPredictedInput(&in);
					m_RtPfSimWorld->Tick();
					if(!m_RtPfSimWorld->GetCharacterById(LocalID))
					{
						Died = true;
						break;
					}
					if(pBot->m_FreezeTime <= 0)
						PfCheckFreeze(m_RtPfSimWorld, pBot, PrevPos, pBot->m_Pos);
					if(PfLineTouchesForbidden(m_pRtForbiddenGrid, m_MapWidth, m_MapHeight, PrevPos, pBot->m_Pos))
					{
						Died = true;
						break;
					}
					if(pBot->m_FreezeTime > 0)
					{
						if(g_Config.m_KxRtPfFreezeSupport == 0)
						{
							Died = true;
							break;
						}
						FreezeTicks++;
						break;
					}
					if(!guideAir)
					{
						const vec2 Dir = guideDir(pBot->m_Pos);
						if(length(Dir) > 0.01f && length(pBot->Core()->m_Vel) > 1.0f)
							AlignPenalty += 1.0f - dot(Dir, normalize(pBot->Core()->m_Vel));
					}
					PrevPos = pBot->m_Pos;
				}
				if(Died)
					continue;
				const float EndDist = fieldDist(pBot->m_Pos);
				const bool OffRoute = EndDist >= 1e17f;
				const float Progress = OffRoute ? 0.0f : (StartDist - EndDist);
				float Score = Progress - AlignPenalty * 0.02f - FreezeTicks * 10000.0f;
				if(OffRoute)
					Score -= 5000.0f;
				const bool Safe = FreezeTicks == 0;
				if((Safe && !BestSeqSafe) || (Safe == BestSeqSafe && Score > BestSeqScore))
				{
					BestSeqSafe = Safe;
					BestSeqScore = Score;
					vBestSeq = std::move(vSeq);
				}
			}
			if(!vBestSeq.empty())
			{
				aCands[0] = vBestSeq.front();
				nCands = 1;
				singleTick = true;
				const int QueueN = std::min(Sequence, (int)vBestSeq.size()) - 1;
				for(int i = 1; i <= QueueN; ++i)
					qPlan.push_back(vBestSeq[i]);
			}
		}
		if(nCands == 0)
		{
			// Fallback: the original candidate fan when the sequence search finds nothing.
			const int HookAngles = g_Config.m_KxRtPfEffort >= 2 ? 32 : 24;
			// KHelpersBuildCandidates works on the Helpers planner snapshot; the RT
			// worker keeps its state as PfAState - same fields, convert explicitly.
			KHelpersState curK;
			curK.Pos = cur.Pos;
			curK.Vel = cur.Vel;
			curK.HookPos = cur.HookPos;
			curK.HookDir = cur.HookDir;
			curK.HookState = cur.HookState;
			curK.HookTick = cur.HookTick;
			curK.Jumped = cur.Jumped;
			curK.JumpedTotal = cur.JumpedTotal;
			nCands = KHelpersBuildCandidates(curK, m_RtPfSimWorld, pBot, pColl, hookLength, HookAngles, aCands);
		}

		float lastDist = fieldDist(cur.Pos);

		float bestScore = -1e9f;
		int best = -1;
		CNetObj_PlayerInput bestIn;
		vec2 bestPos = cur.Pos;
		PfAState bestEnd = cur;
		int bestEndFreeze = curFreeze;
		bool haveSeg = false;
		PfHookSeg bestSeg = {};
		bool bestProgress = false;

		for(int ci = 0; ci < nCands; ci++)
		{
			// backtrack bans: this input already dead-ended from this tick —
			// skip it without re-simulating
			bool banned = false;
			for(const CNetObj_PlayerInput &t : vTried)
			{
				if(t.m_Direction == aCands[ci].m_Direction && t.m_Jump == aCands[ci].m_Jump &&
					t.m_Hook == aCands[ci].m_Hook && t.m_TargetX == aCands[ci].m_TargetX &&
					t.m_TargetY == aCands[ci].m_TargetY)
				{
					banned = true;
					break;
				}
			}
			if(banned)
				continue;
			pBot = RtPfPlaceBot(m_RtPfSimWorld, m_RtPfBaseWorld, LocalID, cur, curFreeze, simTick);
			if(!pBot)
				break;
			vec2 prevPos = cur.Pos;
			int prevHookState = cur.HookState;
			float adjPenalty = 0.0f;
			bool died = false;
			int freezeTicks = 0;
			CCharacterCore firstCore = pBot->GetCore();
			int firstFreeze = curFreeze;
			vec2 firstPos = cur.Pos;
			bool firstGrab = false;
			vec2 firstGrabPos = cur.Pos;

			// fixed lookahead: repeat the candidate's input and score the total
			// progress — like the Pathfinder planner's windows — then commit
			// ONLY this candidate's first tick. A queued sequence tick is
			// already validated, so it is simulated for a single tick only.
			const int EvalDepth = singleTick ? 1 : pf_clamp(g_Config.m_KxRtPfChunk, 1, 32);
			for(int t = 0; t < EvalDepth; t++)
			{
				CNetObj_PlayerInput in = aCands[ci];
				if(in.m_Jump && t > 0)
					in.m_Jump = 0; // single jump impulse, like the Pathfinder windows

				pBot->OnDirectInput(&in);
				m_RtPfSimWorld->m_GameTick = simTick + t + 1;
				pBot->OnPredictedInput(&in);
				m_RtPfSimWorld->Tick();
				if(!m_RtPfSimWorld->GetCharacterById(LocalID))
				{
					died = true; // death rejects the candidate outright
					break;
				}

				// Tab-exact anti-skip freeze check after the engine tick.
				if(pBot->m_FreezeTime <= 0)
					PfCheckFreeze(m_RtPfSimWorld, pBot, prevPos, pBot->m_Pos);

				// RT forbidden zones are absolute walls for the planner.
				if(PfLineTouchesForbidden(m_pRtForbiddenGrid, m_MapWidth, m_MapHeight, prevPos, pBot->m_Pos))
				{
					died = true;
					break;
				}

				if(t == 0)
				{
					// capture the committed tick's end state BEFORE the soft
					// freeze exit — a first-tick freeze is a valid (slow) move
					firstCore = pBot->GetCore();
					firstFreeze = pBot->m_FreezeTime;
					firstPos = pBot->m_Pos;
					firstGrab = firstCore.m_HookState == HOOK_GRABBED && prevHookState != HOOK_GRABBED;
					firstGrabPos = firstPos;
				}

				if(pBot->m_FreezeTime > 0)
				{
					if(g_Config.m_KxRtPfFreezeSupport == 0)
					{
						died = true; // freeze support off — freeze contact rejects the candidate outright
						break;
					}
					freezeTicks++; // ranks below every clean candidate
					break;
				}

				// soft margin — discourage hugging freeze
				int ptx = pf_clamp((int)(pBot->m_Pos.x / 32.0f), 0, m_MapWidth - 1);
				int pty = pf_clamp((int)(pBot->m_Pos.y / 32.0f), 0, m_MapHeight - 1);
				bool adj = false;
				for(int oy = -1; oy <= 1 && !adj; oy++)
					for(int ox = -1; ox <= 1 && !adj; ox++)
						if(IsTileFreeze(pf_clamp(ptx + ox, 0, m_MapWidth - 1), pf_clamp(pty + oy, 0, m_MapHeight - 1)))
							adj = true;
				if(adj)
					adjPenalty += 0.05f;

				prevPos = pBot->m_Pos;
			}
			if(died)
				continue;

			float endDist = fieldDist(pBot->m_Pos);
			bool offRoute = endDist >= 1e17f;
			float progress = offRoute ? 0.0f : (lastDist - endDist);
			float score = progress - adjPenalty;
			if(freezeTicks > 0)
				score -= 10000.0f * freezeTicks;
			if(offRoute)
				score -= 5000.0f;

			if(score > bestScore)
			{
				bestScore = score;
				best = ci;
				bestIn = aCands[ci];
				bestPos = firstPos;
				bestEnd.Pos = firstCore.m_Pos;
				bestEnd.Vel = firstCore.m_Vel;
				bestEnd.HookState = firstCore.m_HookState;
				bestEnd.HookPos = firstCore.m_HookPos;
				bestEnd.HookDir = firstCore.m_HookDir;
				bestEnd.HookTick = firstCore.m_HookTick;
				bestEnd.Jumped = firstCore.m_Jumped;
				bestEnd.JumpedTotal = firstCore.m_JumpedTotal;
				bestEndFreeze = firstFreeze;
				haveSeg = firstGrab;
				if(haveSeg)
					bestSeg = {firstGrabPos, firstCore.m_HookPos};
				bestProgress = !offRoute && freezeTicks == 0 && progress > 0.01f;
			}
		}

		// Commit the winner, or backtrack. Clean progress commits freely;
		// non-progress moves commit while the stall counter allows them (net
		// movement away from the stall anchor also resets it — lateral crawls
		// around walls stay legal); a stalled-out tick is a dead end.
		bool committed = false;
		if(best >= 0 && (bestProgress || stallStreak < StallLimit))
		{
			RtPfChainStep Step;
			Step.Prev = cur;
			Step.PrevFreeze = curFreeze;
			Step.PrevStall = stallStreak;
			Step.PrevStallAnchor = stallAnchor;
			Step.Burn = false;
			Step.Tried = vTried;
			Step.Tried.push_back(bestIn);
			if(bestProgress)
			{
				stallStreak = 0;
				stallAnchor = bestEnd.Pos;
			}
			else
			{
				if(stallStreak == 0)
					stallAnchor = cur.Pos;
				stallStreak++;
				const float dxs = bestEnd.Pos.x - stallAnchor.x;
				const float dys = bestEnd.Pos.y - stallAnchor.y;
				if(dxs * dxs + dys * dys > 64.0f * 64.0f)
				{
					// net movement breaks the stall — lateral crawls stay legal
					stallStreak = 0;
					stallAnchor = bestEnd.Pos;
				}
			}
			const int TailIdx = (int)vTail.size();
			vTail.push_back(bestIn);
			vTailPath.push_back(bestPos);
			if(haveSeg)
				vTailSegs.push_back({bestSeg.teePos, bestSeg.hookPos, TailIdx});
			vChain.push_back(std::move(Step));
			if((int)vChain.size() > ChainMax)
				vChain.erase(vChain.begin()); // rollback stack cap
			cur = bestEnd;
			curFreeze = bestEndFreeze;
			simTick++;
			vTried.clear();
			committed = true;
		}

		if(!committed)
		{
			// The queued sequence belongs to the abandoned branch.
			qPlan.clear();
			// Nothing survived (everything dies / hits forbidden zones / was
			// banned / stalled out) — the DFS pops back to the last choice
			// and tries another branch. With nothing left to undo the plan
			// stops growing: the main thread exhausts it and re-anchors via
			// reconstruct.
			if(!fnDeadEnd())
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			continue;
		}

		// Publish: progress ticks and freeze burns stream at once; stalled
		// segments are held worker-locally so backtracking inside them costs
		// nothing, until they resolve or fill the tail.
		if(bestProgress || curFreeze > 0 || (int)vTail.size() >= TailMax)
			fnFlushTail();
	}

	m_RtPfThreadRunning.store(false);
}
