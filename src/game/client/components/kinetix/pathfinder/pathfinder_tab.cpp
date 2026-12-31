#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>
#include <engine/keys.h>
#include <algorithm>
#include <cmath>

// =========================================================
// PATHFINDER TAB — state machine, flow fields, scoring,
// playback, tile editor and rendering.
// =========================================================

// Release ALL A* search buffers and stop the worker. Safe to call from
// any state — it never touches the player or the map, only search data.
// Without this the heavy buffers (nodes with per-node Traj/Inputs vectors,
// RHEA population) stayed alive across idle periods and corrupted vector
// headers led to crashes on restart (v1.56.165 BUG4).
void CBotNet::PfClearSearchState()
{
	PfThreadStop();
	if(m_PfBaseWorld)
	{
		delete m_PfBaseWorld;
		m_PfBaseWorld = nullptr;
	}
	if(m_PfSimWorld)
	{
		delete m_PfSimWorld;
		m_PfSimWorld = nullptr;
	}
	m_PfLocalID = -1;
	m_PfThreadResult.store(-1);
	PfNodeStoreReset();
	std::vector<KxPfOpenEnt>().swap(m_PfSearch.m_Open);
	std::vector<KxPfOpenEnt>().swap(m_PfSearch.m_BeamReserve);
	std::vector<KxPfOpenEnt>().swap(m_PfSearch.m_OpenBackup);
	m_PfSearch.m_BestG.Clear();
	m_PfSearch.m_GreedyG.Clear();
	m_PfSearch.m_Greedy = false;
	m_PfSearch.m_GreedyTried = false;
	std::unordered_map<uint64_t, PfHookCell>().swap(m_PfSearch.m_HookCells);
	std::vector<uint64_t>().swap(m_PfSearch.m_HookCellOrder);
	m_PfSearch.m_HookCellOrderHead = 0;
	m_PfARefined = false;
	m_PfARefinedInputs.clear();
	m_pPfMapTimeline.reset();
	m_PfARefinedPath.clear();
	m_PfARefinedSegs.clear();
	m_PfAGoalIdx = -1;
	m_PfAStarted = false;
	m_PfAPathReady = false;
	m_PfAExpandCount = 0;
	m_PfFullInputs.clear();
	m_pPfRaceTracks.reset();
	m_PfFullInputsIdx = 0;
	m_PfUiBestDone = 0;
	m_PfUiBestTotal = 0;
	PfInfoResetTab();
}

// Start a fresh search from the active player's predicted state.
void CBotNet::PfResetRun()
{
	auto Abort = [this] {
		PfClearSearchState();
		m_PfVPath.clear();
		m_PfVHookSegs.clear();
		m_PfState = PF_STATE_IDLE;
	};
	CGameClient *pGame = GameClient();
	if(!pGame || !pGame->m_Snap.m_pLocalInfo)
	{
		dbg_msg("pathfinder", "PfResetRun: no game or no local info");
		Abort();
		return;
	}
	const bool DDrace = !m_PfUseExactGoal && g_Config.m_KxPfType == 1;
	const int LocalID = DDrace ? pGame->m_aLocalIds[0] : pGame->m_Snap.m_LocalClientId;
	if(LocalID < 0 || LocalID >= MAX_CLIENTS)
	{
		dbg_msg("pathfinder", "PfResetRun: no local client id");
		Abort();
		return;
	}
	CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(LocalID);
	if(!pChar)
	{
		dbg_msg("pathfinder", "PfResetRun: no predicted character");
		Abort();
		return;
	}
	if(!PfResetRunForDummy(pChar->GetCore().m_Pos, LocalID))
		Abort();
}

// v6.18: the very same tab solver, rooted at an arbitrary client. Used by TAS
// real-world preparation to walk a real dummy from its current position to the
// recorded start position. No helpers / Real-Time Pathfinder code involved.
bool CBotNet::PfResetRunForDummy(vec2 Start, int ClientId)
{
	PfThreadStop();
	m_PfVPath.clear();
	m_PfVHookSegs.clear();
	m_PfChunkCount = 0;
	m_PfTickCounter = 0;

	CGameClient *pGame = GameClient();
	if(!pGame || !pGame->m_Snap.m_pLocalInfo)
	{
		dbg_msg("pathfinder", "PfResetRunForDummy: no game or no local info");
		return false;
	}

	if(!m_MapGridLoaded)
		LoadMapGrid();
	if(!m_MapGridLoaded)
	{
		dbg_msg("pathfinder", "PfResetRunForDummy: map grid failed to load");
		return false;
	}

	if(ClientId < 0)
	{
		dbg_msg("pathfinder", "PfResetRunForDummy: no client id");
		return false;
	}
	CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(ClientId);
	if(!pChar)
	{
		dbg_msg("pathfinder", "PfResetRunForDummy: no predicted character");
		return false;
	}

	const CCharacterCore &Core = pChar->GetCore();
	m_PfStartPos = Start;
	m_PfCurPos = Start;
	m_PfCurVel = Core.m_Vel;
	m_PfCurHookState = Core.m_HookState;
	m_PfCurHookPos = Core.m_HookPos;
	m_PfCurHookDir = Core.m_HookDir;
	m_PfCurHookTick = Core.m_HookTick;
	m_PfCurFreezeTime = pChar->m_FreezeTime;
	m_PfCurJumped = Core.m_Jumped;
	m_PfTotalFreezeTicks = 0;
	m_PfBacktrackIdx = 0;
	for(int i = 0; i < PF_BACKTRACK_DEPTH; i++)
		m_PfBacktrack[i].Reset();

	PfClearSearchState();
	std::vector<SPfParticipant> vParticipants;
	if(!m_PfUseExactGoal && g_Config.m_KxPfType == 1)
	{
		const int Count = std::clamp(g_Config.m_KxPfDummies, 2, 6);
		for(int Slot = 0; Slot < MAX_DUMMIES && (int)vParticipants.size() < Count; ++Slot)
		{
			const int Id = pGame->m_aLocalIds[Slot];
			if((Slot && !Client()->DummyConnected(Slot)) || Id < 0 || Id >= MAX_CLIENTS ||
				!pGame->m_PredictedWorld.GetCharacterById(Id) ||
				std::any_of(vParticipants.begin(), vParticipants.end(), [Id](const SPfParticipant &P) { return P.m_ClientId == Id; }))
				continue;
			vParticipants.push_back({Slot, Id});
		}
		if((int)vParticipants.size() != Count || vParticipants.front().m_Slot != 0 || vParticipants.front().m_ClientId != ClientId)
		{
			char aMessage[160];
			str_format(aMessage, sizeof(aMessage), "Pathfinder DDrace needs Main and %d connected dummies. Found %d of %d players.", Count - 1, (int)vParticipants.size(), Count);
			pGame->m_Chat.Echo(aMessage);
			return false;
		}
	}
	if(!m_PfUseExactGoal)
		m_PfInfoRunId = PfInfoBegin(false);

	m_PfVPath.push_back(Start);

	// Force a flow-field rebuild with the currently active finish sources.
	if(m_PfFlowField)
	{
		delete[] m_PfFlowField;
		m_PfFlowField = nullptr;
	}
	m_PfFinishTiles.clear();
	PfComputeFlowField(m_PfStartPos);

	const std::vector<vec2> &vFinishes = PfActiveFinishTiles();
	if(vFinishes.empty())
	{
		dbg_msg("pathfinder", "PfResetRun: no finish tiles (paint custom finish tiles or play a map with finish)");
		if(!m_PfUseExactGoal)
			PfInfoFinish(false, m_PfInfoRunId, PfInfoRetainedBytes(false), false);
		return false;
	}

	const char *pFlowStatus = "unavailable";
	if(m_PfFlowField)
	{
		int sTX = pf_clamp((int)(m_PfStartPos.x / 32.0f), 0, m_MapWidth - 1);
		int sTY = pf_clamp((int)(m_PfStartPos.y / 32.0f), 0, m_MapHeight - 1);
		float d = m_PfFlowField[sTY * m_MapWidth + sTX];
		pFlowStatus = (d < 1e17f) ? "reachable" : "grid-unreachable (A* uses air-distance heuristic)";
	}

	dbg_msg("pathfinder", "PfResetRun: start=(%.0f,%.0f) finishes=%d flow=%s",
		Start.x, Start.y, (int)vFinishes.size(), pFlowStatus);

	// Snapshot the predicted world for the worker thread. The worker never
	// touches GameClient() — it only reads from this snapshot.
	if(m_PfBaseWorld)
		delete m_PfBaseWorld;
	m_PfBaseWorld = new CGameWorld();
	if(m_PfUseExactGoal)
		m_PfBaseWorld->CopyWorld(&pGame->m_PredictedWorld);
	else if(!m_PfBaseWorld->CopyWorldForSimulation(pGame->m_PredictedWorld))
	{
		delete m_PfBaseWorld;
		m_PfBaseWorld = nullptr;
		dbg_msg("pathfinder", "PfResetRun: could not capture an isolated simulation world");
		if(!m_PfUseExactGoal)
			PfInfoFinish(false, m_PfInfoRunId, PfInfoRetainedBytes(false), false);
		return false;
	}
	m_PfLocalID = ClientId;
	if(!m_PfUseExactGoal && vParticipants.empty() && g_Config.m_KxPfType == 0 && g_Config.m_KxPfAlgorithm == 0)
		PfPrepareRacelineWorld(*m_PfBaseWorld, ClientId);
	else if(!vParticipants.empty())
	{
		CGameWorld &World = *m_PfBaseWorld;
		World.m_LocalClientId = ClientId;
		World.m_WorldConfig.m_PredictFreeze = 1;
		World.m_WorldConfig.m_PredictWeapons = true;
		World.m_WorldConfig.m_PredictTeleports = true;
		World.m_WorldConfig.m_PredictTiles = true;
		World.m_WorldConfig.m_PredictDDRace = true;
		// Prediction only receives nearby pickups. Rebuild the complete map in the private snapshot.
		while(CEntity *pPickup = World.FindFirst(CGameWorld::ENTTYPE_PICKUP))
			delete pPickup;
		CTas::AddMapPickups(World);
	}

	PfThreadStart(std::move(vParticipants));
	m_PfAStarted = true;
	return true;
}

void CBotNet::PfPrepareRacelineWorld(CGameWorld &World, int LocalID)
{
	World.m_LocalClientId = LocalID;
	World.m_WorldConfig.m_PredictFreeze = 1;
	World.m_WorldConfig.m_PredictWeapons = true;
	World.m_WorldConfig.m_PredictTeleports = true;
	World.m_WorldConfig.m_PredictTiles = true;
	World.m_WorldConfig.m_PredictDDRace = true;
	// The snapshot only contains pickups in view. Even movement-only paths
	// must simulate incidental pickups; the toggle controls planning and fire.
	while(CEntity *pPickup = World.FindFirst(CGameWorld::ENTTYPE_PICKUP))
		delete pPickup;
	CTas::AddMapPickups(World);
	World.PrepareMapTimeline();
}

// kx_pf_paste: copy the found path into the TAS Playground as the current run.
void CBotNet::PfPasteToTas()
{
	if(!m_PfAPathReady)
	{
		dbg_msg("pathfinder", "kx_pf_paste: path not ready (run pathfinder first, or press Stop after it finds a path)");
		return;
	}
	if(m_PfFullInputs.empty())
	{
		dbg_msg("pathfinder", "kx_pf_paste: m_PfFullInputs is empty");
		return;
	}
	std::vector<std::pair<vec2, vec2>> vSegs;
	for(const PfHookSeg &Seg : m_PfVHookSegs)
		vSegs.emplace_back(Seg.teePos, Seg.hookPos);
	const auto pTracks = m_pPfRaceTracks;
	if(pTracks)
		GameClient()->m_Tas.PasteRun(m_PfFullInputs, m_PfVPath, vSegs, *pTracks);
	else
		GameClient()->m_Tas.PasteRun(m_PfFullInputs, m_PfVPath, vSegs);
}

// =========================================================
// FLOW FIELD + SCORE FIELD
//
// Two fields, each filled by the same two-phase BFS:
//   Phase 1: freeze tiles impassable — freeze-free routes win when they
//            exist (freeze tiles stay 1e18 = unreachable).
//   Phase 2: only if Phase 1 did not reach the run start — freeze becomes
//            passable at normal cost (the only route crosses freeze).
// Forbidden zones are always impassable (via the walk predicates).
// =========================================================

void CBotNet::PfComputeFlowField(const vec2 &StartPos, bool IgnoreForbidden)
{
	if(!m_MapGridLoaded || m_MapWidth <= 0 || m_MapHeight <= 0)
		return;

	int Size = m_MapWidth * m_MapHeight;
	if(!m_PfFlowField || m_PfFinishTiles.empty())
	{
		if(m_PfFlowField)
			delete[] m_PfFlowField;
		m_PfFlowField = new float[Size];
		m_PfFinishTiles.clear();
		for(int ty = 0; ty < m_MapHeight; ty++)
		{
			for(int tx = 0; tx < m_MapWidth; tx++)
			{
				int idx = ty * m_MapWidth + tx;
				if(m_pMapGrid[idx] == TILE_FINISH || m_pFrontGrid[idx] == TILE_FINISH)
					m_PfFinishTiles.push_back(vec2(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f));
			}
		}
	}

	const std::vector<vec2> &vSources = PfActiveFinishTiles();
	if(vSources.empty())
	{
		for(int i = 0; i < Size; i++)
			m_PfFlowField[i] = 1e18f;
		return;
	}

	// IgnoreForbidden: the tunnel generator builds its route field with the
	// painted forbidden zones lifted — otherwise regenerating a tunnel is
	// blocked by the previous tunnel's own zones (the field never reaches
	// the start and the button silently does nothing).
	auto fnTileWalk = [this, IgnoreForbidden](int tx, int ty) -> bool {
		if(IgnoreForbidden)
		{
			if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
				return false;
			int idx = ty * m_MapWidth + tx;
			unsigned char tile = m_pMapGrid[idx];
			if(tile == TILE_SOLID || tile == TILE_DEATH || tile == TILE_NOHOOK)
				return false;
			unsigned char ftile = m_pFrontGrid[idx];
			if(ftile == TILE_SOLID || ftile == TILE_DEATH)
				return false;
			return true;
		}
		return IsTileWalkable(tx, ty);
	};
	auto fnTileFreeze = [this](int tx, int ty) -> bool {
		if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
			return false;
		int idx = ty * m_MapWidth + tx;
		return m_pMapGrid[idx] == TILE_FREEZE || m_pMapGrid[idx] == TILE_DFREEZE ||
		       m_pFrontGrid[idx] == TILE_FREEZE || m_pFrontGrid[idx] == TILE_DFREEZE;
	};

	std::vector<std::pair<int, int>> vSrcTiles;
	// Only the legacy flow fields need an in-map projection. The goal and
	// editor masks keep their actual world positions.
	for(const vec2 &fp : vSources)
	{
		const int tx = std::clamp((int)(fp.x / 32.0f), 0, m_MapWidth - 1);
		const int ty = std::clamp((int)(fp.y / 32.0f), 0, m_MapHeight - 1);
		vSrcTiles.emplace_back(tx, ty);
	}

	// Freedom Path: tiles far from any non-air tile (walls, freeze,
	// teleports, painted forbidden zones) are cheaper to traverse, so
	// the flow field prefers open space. Ratio is stored x10 in config
	// and additionally scaled down x10: the raw square was far too
	// aggressive (even x0.1 warped every route).
	const float freedomRatio = (g_Config.m_KxPfFreedom != 0) ? (float)g_Config.m_KxPfFreedomRatio / 100.0f : 0.0f;
	std::vector<float> vHop;
	if(freedomRatio > 0.0f)
	{
		std::vector<int> vClear(Size, -1);
		std::vector<std::pair<int, int>> vBfs;
		vBfs.reserve(Size);
		for(int ty = 0; ty < m_MapHeight; ty++)
		{
			for(int tx = 0; tx < m_MapWidth; tx++)
			{
				int idx = ty * m_MapWidth + tx;
				if(m_pMapGrid[idx] != TILE_AIR || m_pFrontGrid[idx] != TILE_AIR ||
					(m_pForbiddenGrid && m_pForbiddenGrid[idx]))
				{
					vClear[idx] = 0;
					vBfs.push_back(std::make_pair(tx, ty));
				}
			}
		}
		static const int s_hopDr[] = {-1, 1, 0, 0};
		static const int s_hopDc[] = {0, 0, -1, 1};
		for(size_t qi = 0; qi < vBfs.size(); qi++)
		{
			int x = vBfs[qi].first, y = vBfs[qi].second;
			int d = vClear[y * m_MapWidth + x];
			for(int k = 0; k < 4; k++)
			{
				int nx = x + s_hopDc[k], ny = y + s_hopDr[k];
				if(nx < 0 || ny < 0 || nx >= m_MapWidth || ny >= m_MapHeight)
					continue;
				int nIdx = ny * m_MapWidth + nx;
				if(vClear[nIdx] >= 0)
					continue;
				vClear[nIdx] = d + 1;
				vBfs.push_back(std::make_pair(nx, ny));
			}
		}
		vHop.resize(Size);
		for(int i = 0; i < Size; i++)
		{
			float speed = 1.0f + freedomRatio * (float)vClear[i];
			vHop[i] = 1.0f / (speed * speed);
		}
	}
	const float *pHop = vHop.empty() ? nullptr : vHop.data();

	PfBfsFill(m_PfFlowField, m_MapWidth, m_MapHeight, vSrcTiles, fnTileWalk, fnTileFreeze, false, pHop);

	bool phase1ReachedStart = false;
	{
		int startTX = (int)(StartPos.x / 32.0f);
		int startTY = (int)(StartPos.y / 32.0f);
		if(startTX >= 0 && startTY >= 0 && startTX < m_MapWidth && startTY < m_MapHeight &&
			(StartPos.x != 0.0f || StartPos.y != 0.0f))
			phase1ReachedStart = m_PfFlowField[startTY * m_MapWidth + startTX] < 1e17f;
	}
	if(!phase1ReachedStart && g_Config.m_KxPfFreezeSupport != 0)
		PfBfsFill(m_PfFlowField, m_MapWidth, m_MapHeight, vSrcTiles, fnTileWalk, fnTileFreeze, true, pHop);

	// Score field: 4x resolution (8px cells) for sub-tile distance scoring.
	m_PfScoreFieldW = m_MapWidth * 4;
	m_PfScoreFieldH = m_MapHeight * 4;
	int scoreSize = m_PfScoreFieldW * m_PfScoreFieldH;
	if(m_PfScoreField)
		delete[] m_PfScoreField;
	m_PfScoreField = new float[scoreSize];

	auto fnSubWalk = [this](int scx, int scy) -> bool {
		int tx = scx / 4;
		int ty = scy / 4;
		if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
			return false;
		int idx = ty * m_MapWidth + tx;
		if(m_pForbiddenGrid && m_pForbiddenGrid[idx])
			return false;
		unsigned char t = m_pMapGrid[idx];
		unsigned char ft = m_pFrontGrid[idx];
		return t != TILE_SOLID && t != TILE_DEATH && ft != TILE_DEATH;
	};
	auto fnSubFreeze = [this](int scx, int scy) -> bool {
		int tx = scx / 4;
		int ty = scy / 4;
		if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
			return false;
		int idx = ty * m_MapWidth + tx;
		return m_pMapGrid[idx] == TILE_FREEZE || m_pMapGrid[idx] == TILE_DFREEZE ||
		       m_pFrontGrid[idx] == TILE_FREEZE || m_pFrontGrid[idx] == TILE_DFREEZE;
	};

	std::vector<std::pair<int, int>> vSrcSub;
	for(const vec2 &fp : vSources)
	{
		const int scx = std::clamp((int)(fp.x / 8.0f), 0, m_PfScoreFieldW - 1);
		const int scy = std::clamp((int)(fp.y / 8.0f), 0, m_PfScoreFieldH - 1);
		vSrcSub.emplace_back(scx, scy);
	}

	PfBfsFill(m_PfScoreField, m_PfScoreFieldW, m_PfScoreFieldH, vSrcSub, fnSubWalk, fnSubFreeze, false);

	bool scorePhase1ReachedStart = false;
	{
		int startSCX = (int)(StartPos.x / 8.0f);
		int startSCY = (int)(StartPos.y / 8.0f);
		if(startSCX >= 0 && startSCY >= 0 && startSCX < m_PfScoreFieldW && startSCY < m_PfScoreFieldH &&
			(StartPos.x != 0.0f || StartPos.y != 0.0f))
			scorePhase1ReachedStart = m_PfScoreField[startSCY * m_PfScoreFieldW + startSCX] < 1e17f;
	}
	if(!scorePhase1ReachedStart && g_Config.m_KxPfFreezeSupport != 0)
		PfBfsFill(m_PfScoreField, m_PfScoreFieldW, m_PfScoreFieldH, vSrcSub, fnSubWalk, fnSubFreeze, true);
}

#include <chrono>

static double PfNowSec()
{
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

bool CBotNet::SPfSearchPreview::TakeTip(vec2 Tip)
{
	if(m_Tips == MAX_BRANCHES)
		return false;
	// Several input/weapon states can produce the same visible line.
	for(int i = 0; i < m_Tips; ++i)
		if(distance(m_aTips[i], Tip) < 4.f)
			return false;
	m_aTips[m_Tips++] = Tip;
	return true;
}

void CBotNet::SPfSearchPreview::AddSegment(vec2 From, vec2 To)
{
	// Don't join a portal entrance to its exit across the map.
	if(From != To && distance(From, To) < 256.f)
		m_vBranches.emplace_back(From, To);
}

void CBotNet::PfPublishSearchPreview(bool RealTime, uint64_t RunId, SPfSearchPreview &&Preview)
{
	const int Index = RealTime ? 1 : 0;
	Preview.m_Time = PfNowSec();
	auto pFrame = std::make_shared<const SPfSearchPreview>(std::move(Preview));
	std::lock_guard<std::mutex> Lock(m_PfInfoMutex);
	const auto &Stats = m_aPfInfoStats[Index];
	if(!Stats.Running || !RunId || Stats.RunId != RunId)
		return;
	auto &Frames = m_aPfPreviewFrames[Index];
	std::move_backward(Frames.begin(), Frames.end() - 1, Frames.end());
	Frames.front() = std::move(pFrame);
}

CBotNet::TPfPreviewFrames CBotNet::PfGetSearchPreview(bool RealTime)
{
	std::lock_guard<std::mutex> Lock(m_PfInfoMutex);
	return m_aPfPreviewFrames[RealTime ? 1 : 0];
}

uint64_t CBotNet::PfInfoBegin(bool RealTime)
{
	std::lock_guard<std::mutex> Lock(m_PfInfoMutex);
	const int Index = RealTime ? 1 : 0;
	m_aPfPreviewFrames[Index] = {};
	SPfUiStats &Stats = m_aPfInfoStats[Index];
	Stats = {};
	if(++m_PfInfoRunSerial == 0)
		++m_PfInfoRunSerial;
	Stats.RunId = m_PfInfoRunSerial;
	Stats.Running = true;
	m_aPfInfoStartedAt[Index] = PfNowSec();
	return Stats.RunId;
}

void CBotNet::PfInfoClear(bool RealTime)
{
	std::lock_guard<std::mutex> Lock(m_PfInfoMutex);
	const int Index = RealTime ? 1 : 0;
	m_aPfPreviewFrames[Index] = {};
	m_aPfInfoStats[Index] = {};
	m_aPfInfoStartedAt[Index] = 0.0;
}

void CBotNet::PfInfoResetTab()
{
	// TAS preparation sets ExactGoal before both reset and restore. Its
	// temporary use of the solver must preserve completed ordinary Info.
	if(!m_PfUseExactGoal || !m_MapGridLoaded)
	{
		PfInfoClear(false);
		m_PfInfoRunId = 0;
	}
}

void CBotNet::PfInfoPublish(bool RealTime, const SPfUiStats &Stats)
{
	std::lock_guard<std::mutex> Lock(m_PfInfoMutex);
	SPfUiStats &Published = m_aPfInfoStats[RealTime ? 1 : 0];
	if(Stats.RunId == 0 || Stats.RunId != Published.RunId || !Published.Running)
		return;
	Published = Stats;
	Published.Running = true;
	Published.Finished = false;
}

void CBotNet::PfInfoFinish(bool RealTime, uint64_t RunId, uint64_t RetainedBytes, bool ValidRoute)
{
	std::lock_guard<std::mutex> Lock(m_PfInfoMutex);
	const int Index = RealTime ? 1 : 0;
	SPfUiStats &Stats = m_aPfInfoStats[Index];
	if(RunId == 0 || Stats.RunId != RunId)
		return;
	m_aPfPreviewFrames[Index] = {};
	if(Stats.Running)
		Stats.GenerationTime = std::max(0.0, PfNowSec() - m_aPfInfoStartedAt[Index]);
	Stats.Running = false;
	Stats.Finished = true;
	Stats.MemoryBytes = RetainedBytes;
	Stats.RawMemoryBytes = RetainedBytes; // Native search does not compress storage.
	if(!ValidRoute)
	{
		Stats.Time = 0.0;
		Stats.Started = false;
		Stats.ReachedFinish = false;
	}
	if(!Stats.ReachedFinish)
		Stats.RaceTime = -1.0;
	Stats.Eta = Stats.ReachedFinish ? 0.0 : -1.0;
}

namespace
{
	template<typename T>
	uint64_t PfInfoBufferBytes(const std::vector<T> &Buffer)
	{
		return (uint64_t)Buffer.capacity() * sizeof(T);
	}
}

// Called by the coordinator or after joining it. Only persistent route/model
// storage is charged here; the coordinator adds its local native collections.
uint64_t CBotNet::PfInfoRetainedBytes(bool RealTime)
{
	uint64_t Bytes = 0;
	const uint64_t Cells = m_MapWidth > 0 && m_MapHeight > 0 ? (uint64_t)m_MapWidth * m_MapHeight : 0;
	if(RealTime)
	{
		std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
		const CGameWorld *pBase = m_RtPfAStar.BaseWorld.get();
		if(pBase)
			Bytes += pBase->SimulationMemoryUsage();
		for(const CGameWorld *pWorld : {m_RtPfAStar.PendingBaseWorld.get(), m_RtPfAStar.SimWorld.get()})
			if(pWorld)
				Bytes += pBase ? pWorld->SimulationMemoryUsageComparedTo(*pBase) : pWorld->SimulationMemoryUsage();
		Bytes += PfInfoBufferBytes(m_RtPfInputs) + PfInfoBufferBytes(m_RtPfPath) + PfInfoBufferBytes(m_RtPfHookSegs) +
			 PfInfoBufferBytes(m_RtPfExpectedStates) + PfInfoBufferBytes(m_RtPfExpectedFreeze) +
			 PfInfoBufferBytes(m_RtPfOutInputs) + PfInfoBufferBytes(m_RtPfOutPath) + PfInfoBufferBytes(m_RtPfOutSegs) +
			 PfInfoBufferBytes(m_RtPfOutStates) + PfInfoBufferBytes(m_RtPfOutFreeze) + PfInfoBufferBytes(m_RtPfPreviewPath) +
			 PfInfoBufferBytes(m_RtPfStartupInputs) +
			 PfInfoBufferBytes(m_RtPfModelInputs) + PfInfoBufferBytes(m_RtPfModelContext) +
			 PfInfoBufferBytes(m_RtPfAStar.GoalTiles) + PfInfoBufferBytes(m_RtPfAStar.ExternalInputs) +
			 PfInfoBufferBytes(m_RtPfAStar.PendingIncrementalInputs) + PfInfoBufferBytes(m_RtPfAStar.FlowField) +
			 PfInfoBufferBytes(m_RtPfAStar.ForbiddenGrid) + PfInfoBufferBytes(m_RtPfAStar.CustomFinishGrid);
		// Main-thread-only editor buffers and passed-path render history are
		// outside this search-owned estimate; they are not guarded by this mutex.
	}
	else
	{
		std::lock_guard<std::mutex> Lock(m_PfDataMutex);
		if(m_PfBaseWorld)
			Bytes += m_PfBaseWorld->SimulationMemoryUsage();
		if(m_PfSimWorld)
			Bytes += m_PfBaseWorld ? m_PfSimWorld->SimulationMemoryUsageComparedTo(*m_PfBaseWorld) : m_PfSimWorld->SimulationMemoryUsage();
		Bytes += PfInfoBufferBytes(m_PfFullInputs) + PfInfoBufferBytes(m_PfVPath) + PfInfoBufferBytes(m_PfVHookSegs) +
			 PfInfoBufferBytes(m_PfARefinedInputs) + PfInfoBufferBytes(m_PfARefinedPath) + PfInfoBufferBytes(m_PfARefinedSegs) +
			 PfInfoBufferBytes(m_PfVPathRender) + PfInfoBufferBytes(m_PfVHookSegsRender) +
			 PfInfoBufferBytes(m_PfVBranchSegsRender) +
			 PfInfoBufferBytes(m_PfFinishTiles) + PfInfoBufferBytes(m_PfForbiddenTiles) + PfInfoBufferBytes(m_PfCustomFinishTiles);
		Bytes += (m_PfFlowField ? Cells * sizeof(float) : 0) + (m_pForbiddenGrid ? Cells : 0) + (m_pCustomFinishGrid ? Cells : 0);
		if(m_pPfMapTimeline)
			Bytes += PfInfoBufferBytes(*m_pPfMapTimeline);
		if(m_pPfRaceTracks)
		{
			Bytes += PfInfoBufferBytes(*m_pPfRaceTracks);
			for(const auto &Track : *m_pPfRaceTracks)
				Bytes += PfInfoBufferBytes(Track.m_vFrames);
		}
		if(m_PfScoreField && m_PfScoreFieldW > 0 && m_PfScoreFieldH > 0)
			Bytes += (uint64_t)m_PfScoreFieldW * m_PfScoreFieldH * sizeof(float);
	}
	return Bytes;
}

uint64_t CBotNet::PfInfoResultBytes(const PfChunkResult &Result)
{
	return sizeof(Result) + PfInfoBufferBytes(Result.inputs) + PfInfoBufferBytes(Result.traj) +
	       PfInfoBufferBytes(Result.hookSegs) + PfInfoBufferBytes(Result.states) +
	       PfInfoBufferBytes(Result.freezes) + PfInfoBufferBytes(Result.hookTicks) +
	       (Result.pMapTimeline ? PfInfoBufferBytes(*Result.pMapTimeline) : 0);
}

void CBotNet::PfGetInfoStats(bool RealTime, SPfUiStats &Stats)
{
	std::lock_guard<std::mutex> Lock(m_PfInfoMutex);
	const int Index = RealTime ? 1 : 0;
	Stats = m_aPfInfoStats[Index];
	if(Stats.Running)
	{
		Stats.GenerationTime = std::max(0.0, PfNowSec() - m_aPfInfoStartedAt[Index]);
		if(Stats.Percent >= 0.5f && Stats.Percent < 100.0f && Stats.GenerationTime > 0.05)
			Stats.Eta = Stats.GenerationTime * (100.0 - Stats.Percent) / Stats.Percent;
	}
	if(!Stats.Started || (!Stats.Running && !Stats.ReachedFinish))
		Stats.RaceTime = -1.0;
}

// Per-update step of the state machine. The search itself runs on the
// worker thread; this polls the result and drives the playback cursor.
void CBotNet::UpdatePathfinder()
{
	if(m_PfState != PF_STATE_RUNNING)
		return;
	if(!m_MapGridLoaded)
		LoadMapGrid();
	if(!m_MapGridLoaded)
	{
		m_PfState = PF_STATE_FINISHED;
		return;
	}

	if(m_PfFlowField == nullptr || (m_PfFinishTiles.empty() && m_PfCustomFinishTiles.empty()))
		PfComputeFlowField(m_PfStartPos);
	if(m_PfFinishTiles.empty() && m_PfCustomFinishTiles.empty())
	{
		dbg_msg("pathfinder", "no finish tiles — stopping");
		m_PfState = PF_STATE_FINISHED;
		return;
	}

	// Playback phase: path found, advance the visual chunk cursor.
	if(m_PfAPathReady)
	{
		m_PfTickCounter++;
		int perf = pf_clamp(g_Config.m_KxPfPerf, 1, 100);
		int tickInterval = (perf >= 100) ? 1 : 60 * (100 - perf) + 1;
		if(m_PfTickCounter < tickInterval)
			return;
		m_PfTickCounter = 0;

		if(m_PfFullInputsIdx >= m_PfFullInputs.size())
		{
			m_PfState = PF_STATE_FINISHED;
			return;
		}
		size_t endIdx = m_PfFullInputsIdx + 10;
		if(endIdx > m_PfFullInputs.size())
			endIdx = m_PfFullInputs.size();
		m_PfFullInputsIdx = endIdx;
		m_PfChunkCount++;
		if(m_PfFullInputsIdx >= m_PfFullInputs.size())
			m_PfState = PF_STATE_FINISHED;
		return;
	}

	// Search phase: poll the worker result.
	int result = m_PfThreadResult.load();
	if(result == 0)
		return; // still searching

	if(!m_PfUseExactGoal)
	{
		PfThreadStop();
		if(m_PfARefined && !m_PfARefinedPath.empty())
		{
			PfAStarReconstruct();
			m_PfAPathReady = m_PfVPath.size() == m_PfFullInputs.size() + 1 &&
					 (result == 1 || !m_PfFullInputs.empty());
			m_PfFullInputsIdx = m_PfFullInputs.size();
			if(m_PfAPathReady)
				dbg_msg("pathfinder", "%s: %d ticks, %d expansions",
					result == 1 ? "path found" : "best partial path",
					(int)m_PfFullInputs.size(), m_PfAExpandCount);
		}
		if(!m_PfAPathReady)
		{
			std::lock_guard<std::mutex> Lock(m_PfDataMutex);
			m_PfVPath.clear();
			m_PfVHookSegs.clear();
			m_PfFullInputs.clear();
			m_pPfRaceTracks.reset();
			m_PfFullInputsIdx = 0;
			m_PfAGoalIdx = -1;
		}
		PfInfoFinish(false, m_PfInfoRunId, PfInfoRetainedBytes(false), m_PfAPathReady);
		m_PfState = PF_STATE_FINISHED;
		return;
	}

	const bool FreezeSupport = m_PfUseExactGoal ? PfEffortFreezeSupport() : m_PfRunFreezeSupport;
	if(result == 1 && !FreezeSupport
		&& m_PfAGoalIdx >= 0 && m_PfAGoalIdx < PfNodeTotal()
		&& PfNodeGet(m_PfAGoalIdx).FreezeChainTicks > 0)
	{
		dbg_msg("pathfinder", "result rejected: goal node carries %d freeze ticks", PfNodeGet(m_PfAGoalIdx).FreezeChainTicks);
		result = -1;
	}

	if(result == 1
		&& m_PfAGoalIdx >= 0 && m_PfAGoalIdx < PfNodeTotal()
		&& PfNodeGet(m_PfAGoalIdx).ForbiddenChainTicks > 0)
	{
		dbg_msg("pathfinder", "result rejected: goal node carries %d forbidden ticks", PfNodeGet(m_PfAGoalIdx).ForbiddenChainTicks);
		result = -1;
	}

	if(result == 1)
	{
		PfAStarReconstruct();
		if(m_PfAGoalIdx < 0)
		{
			m_PfState = PF_STATE_FINISHED;
			return;
		}
		m_PfAPathReady = true;
		m_PfFullInputsIdx = 0;
		dbg_msg("pathfinder", "path found: %d ticks, %d nodes, %d expansions",
			(int)m_PfFullInputs.size(), PfNodeTotal(), m_PfAExpandCount);
		return;
	}

	// result == -1: no complete path. Reconstruct the best partial branch
	// (lowest H = closest to a finish) so Play still works and the user sees
	// how far the search got, instead of a dead "Finish" button.
	{
		int bestIdx = -1;
		float bestH = 1e18f;
		int bestCleanIdx = -1;
		float bestCleanH = 1e18f;
		bool allowFrozen = FreezeSupport;
		for(int i = 0; i < PfNodeTotal(); i++)
		{
			const AStarNode node = PfNodeGet(i);
			if(node.ParentIdx < 0)
				continue;
			if(node.H < bestH)
			{
				bestH = node.H;
				bestIdx = i;
			}
			if(!allowFrozen && node.FreezeChainTicks <= 0 && node.ForbiddenChainTicks <= 0 && node.H < bestCleanH)
			{
				bestCleanH = node.H;
				bestCleanIdx = i;
			}
		}
		if(bestCleanIdx >= 0)
			bestIdx = bestCleanIdx;
		else if(!allowFrozen)
			bestIdx = -1;
		if(bestIdx >= 0 && PfNodeGet(bestIdx).ForbiddenChainTicks > 0)
			bestIdx = -1;
		if(bestIdx >= 0)
		{
			m_PfAGoalIdx = bestIdx;
			PfAStarReconstruct();
			if(!m_PfFullInputs.empty())
			{
				m_PfAPathReady = true;
				m_PfFullInputsIdx = 0;
				dbg_msg("pathfinder", "no complete path — showing best partial (%d ticks, %d nodes, %d expansions)",
					(int)m_PfFullInputs.size(), PfNodeTotal(), m_PfAExpandCount);
			}
			else
				dbg_msg("pathfinder", "no path found (%d expansions, %d nodes)", m_PfAExpandCount, PfNodeTotal());
		}
		else
			dbg_msg("pathfinder", "no path found (%d expansions, %d nodes)", m_PfAExpandCount, PfNodeTotal());
	}
	m_PfState = PF_STATE_FINISHED;
}

void CBotNet::PfGetUiStats(bool &outRunning, bool &outFinished, float &outPercent,
	int &outDoneTiles, int &outTotalTiles, double &outElapsedSec, double &outEtaSec,
	double &outPathTimeSec, double &outGenTimeSec)
{
	if(!m_PfUseExactGoal)
	{
		SPfUiStats Stats;
		PfGetInfoStats(false, Stats);
		outRunning = Stats.Running;
		outFinished = Stats.Finished;
		outPercent = Stats.Percent;
		outDoneTiles = Stats.DoneTiles;
		outTotalTiles = Stats.TotalTiles;
		outElapsedSec = Stats.GenerationTime;
		outEtaSec = Stats.Eta;
		outPathTimeSec = Stats.Time;
		outGenTimeSec = Stats.GenerationTime;
		return;
	}
	outRunning = (m_PfState == PF_STATE_RUNNING);
	outFinished = (m_PfState == PF_STATE_FINISHED);
	outPercent = 0.0f;
	outDoneTiles = 0;
	outTotalTiles = 0;
	outElapsedSec = 0.0;
	outEtaSec = -1.0;
	outPathTimeSec = 0.0;
	outGenTimeSec = 0.0;

	if(outRunning && m_PfGenLastState != PF_STATE_RUNNING)
	{
		m_PfGenStartTime = PfNowSec();
		m_PfGenEndTime = 0.0;
	}
	if(m_PfGenLastState == PF_STATE_RUNNING && m_PfState == PF_STATE_FINISHED && m_PfGenEndTime <= 0.0)
		m_PfGenEndTime = PfNowSec();
	m_PfGenLastState = m_PfState;

	if(outRunning)
	{
		outElapsedSec = (m_PfGenStartTime > 0.0) ? PfNowSec() - m_PfGenStartTime : 0.0;
		if(outElapsedSec < 0.0)
			outElapsedSec = 0.0;

		int flowTotal = 0;
		int flowDone = 0;
		bool flowValid = false;
		bool probeLive = false;
		vec2 probePos = m_PfCurPos;
		{
			std::lock_guard<std::mutex> lk(m_PfDataMutex);
			if(m_PfAPathReady)
			{
				size_t i = m_PfFullInputsIdx;
				if(i > 0)
					i--;
				if(i < m_PfVPath.size())
				{
					probePos = m_PfVPath[i];
					probeLive = true;
				}
			}
			else if(m_MapGridLoaded && m_PfFlowField && m_MapWidth > 0 && m_MapHeight > 0)
			{
				for(size_t i = m_PfVPath.size(); i-- > 0;)
				{
					vec2 p = m_PfVPath[i];
					int fx = pf_clamp((int)(p.x / 32.0f), 0, m_MapWidth - 1);
					int fy = pf_clamp((int)(p.y / 32.0f), 0, m_MapHeight - 1);
					if(m_PfFlowField[fy * m_MapWidth + fx] < 1e17f)
					{
						probePos = p;
						probeLive = true;
						break;
					}
				}
			}
		}
		if(m_MapGridLoaded && m_PfFlowField && m_MapWidth > 0 && m_MapHeight > 0)
		{
			auto fnDist = [&](const vec2 &pos) -> float {
				int tx = pf_clamp((int)(pos.x / 32.0f), 0, m_MapWidth - 1);
				int ty = pf_clamp((int)(pos.y / 32.0f), 0, m_MapHeight - 1);
				return m_PfFlowField[ty * m_MapWidth + tx];
			};
			float dStart = fnDist(m_PfStartPos);
			float dCur = fnDist(probePos);
			if(probeLive && dStart < 1e17f && dStart > 0.001f && dCur < 1e17f)
			{
				float fDone = dStart - dCur;
				if(fDone < 0.0f)
					fDone = 0.0f;
				if(fDone > dStart)
					fDone = dStart;
				flowTotal = (int)(dStart + 0.5f);
				flowDone = (int)(fDone + 0.5f);
				m_PfUiBestTotal = flowTotal;
				m_PfUiBestDone = flowDone;
				flowValid = true;
			}
		}

		if(flowValid)
		{
			outTotalTiles = flowTotal;
			outDoneTiles = flowDone;
			if(flowTotal > 0)
			{
				outPercent = 100.0f * (float)flowDone / (float)flowTotal;
				if(outPercent > 100.0f)
					outPercent = 100.0f;
			}
		}
		else if(m_PfUiBestTotal > 0)
		{
			outTotalTiles = m_PfUiBestTotal;
			outDoneTiles = m_PfUiBestDone;
			outPercent = 100.0f * (float)m_PfUiBestDone / (float)m_PfUiBestTotal;
			if(outPercent > 100.0f)
				outPercent = 100.0f;
		}
		else
		{
			float hRoot = m_PfAHRoot;
			float hBest = m_PfABestH.load(std::memory_order_relaxed);
			if(hRoot > 0.001f && hRoot < 1e17f && hBest < hRoot)
			{
				float frac = (hRoot - hBest) / hRoot;
				if(frac < 0.0f)
					frac = 0.0f;
				outPercent = 100.0f * frac;
				if(outPercent > 95.0f)
					outPercent = 95.0f;
				outTotalTiles = flowTotal;
				outDoneTiles = (int)((float)flowTotal * frac + 0.5f);
			}
		}

		if(outPercent >= 0.5f && outElapsedSec > 0.05)
			outEtaSec = outElapsedSec * (100.0f - outPercent) / outPercent;
	}

	if(outFinished)
	{
		outPathTimeSec = (double)m_PfFullInputs.size() / 50.0;
		if(m_PfGenStartTime > 0.0)
		{
			double endTime = (m_PfGenEndTime > m_PfGenStartTime) ? m_PfGenEndTime : PfNowSec();
			outGenTimeSec = endTime - m_PfGenStartTime;
			if(outGenTimeSec < 0.0)
				outGenTimeSec = 0.0;
		}
	}
}

// Try an alternative candidate from the backtrack buffer (legacy chunk loop).
bool CBotNet::PfBacktrack()
{
	while(m_PfBacktrackIdx > 0)
	{
		m_PfBacktrackIdx--;
		PfBacktrackEntry &entry = m_PfBacktrack[m_PfBacktrackIdx];

		int nextIdx = entry.usedCandidateIdx + 1;
		if(nextIdx >= entry.numCandidates || nextIdx >= (int)entry.candidates.size())
			continue; // no more candidates at this level, pop further

		m_PfCurPos = entry.pos;
		m_PfCurVel = entry.vel;
		m_PfCurHookPos = entry.hookPos;
		m_PfCurHookDir = entry.hookDir;
		m_PfCurHookState = entry.hookState;
		m_PfCurHookTick = entry.hookTick;
		m_PfCurJumped = entry.jumped;
		m_PfCurFreezeTime = entry.freezeTime;
		m_PfTotalFreezeTicks = entry.totalFreezeTicks;

		m_PfVPath.resize(entry.vPathSize);
		m_PfChunkCount = entry.chunkCount;

		PfBacktrackEntry::Candidate &cand = entry.candidates[nextIdx];
		for(size_t i = 1; i < cand.traj.size(); i++)
			m_PfVPath.push_back(cand.traj[i]);

		m_PfCurPos = cand.endPos;
		m_PfCurVel = cand.endVel;
		m_PfCurHookPos = cand.endHookPos;
		m_PfCurHookDir = cand.endHookDir;
		m_PfCurHookState = cand.endHookState;
		m_PfCurHookTick = cand.endHookTick;
		m_PfCurJumped = cand.endJumped;
		m_PfCurFreezeTime = cand.endFreezeTime;
		m_PfTotalFreezeTicks += cand.freezeTicks;

		entry.usedCandidateIdx = nextIdx;
		m_PfBacktrackIdx++;

		dbg_msg("pathfinder", "backtrack: using candidate %d at depth %d", nextIdx, m_PfBacktrackIdx - 1);
		return true;
	}

	return false;
}

// =========================================================
// TILE EDITOR — forbidden zones + custom finish tiles
// =========================================================

static bool PfEditorInRange(int X, int Y, int Width, int Height)
{
	// GameLayerClipped divides rounded pixels by 32 towards zero: the
	// center of tile -201 is -6416, which still maps to -200 there.
	return Width > 0 && Height > 0 && X >= -201 && Y >= -201 && X <= Width + 200 && Y <= Height + 200;
}

bool CBotNet::PfTileCanBeCustomFinish(int tx, int ty)
{
	if(!PfEditorInRange(tx, ty, m_MapWidth, m_MapHeight) || !m_pMapGrid || !m_pFrontGrid)
		return false;
	const int idx = std::clamp(ty, 0, m_MapHeight - 1) * m_MapWidth + std::clamp(tx, 0, m_MapWidth - 1);
	auto fnOk = [](unsigned char t) {
		return t == TILE_AIR || t == TILE_FINISH || t == TILE_FREEZE || t == TILE_DFREEZE ||
			t == TILE_LFREEZE || t == TILE_UNFREEZE || t == TILE_DUNFREEZE || t == TILE_LUNFREEZE;
	};
	return fnOk(m_pMapGrid[idx]) && fnOk(m_pFrontGrid[idx]);
}

void CBotNet::PfEditorBeginChange()
{
	if(m_PfState == PF_STATE_RUNNING)
		PfThreadStop();
}

void CBotNet::PfEditorEndChange()
{
	if(m_PfFlowField)
	{
		delete[] m_PfFlowField;
		m_PfFlowField = nullptr;
	}
	if(m_PfScoreField)
	{
		delete[] m_PfScoreField;
		m_PfScoreField = nullptr;
	}
	m_PfScoreFieldW = 0;
	m_PfScoreFieldH = 0;
	if(m_PfState == PF_STATE_RUNNING)
		PfResetRun();
}

// Both editors use the same mutation rules but own independent paint and
// worker lifetimes. Replacing one color with the other is a single change.
enum class EPfTileEdit
{
	AddForbidden,
	RemoveForbidden,
	AddFinish,
	RemoveFinish,
};

static void PfEditTile(CBotNet &Bot, int X, int Y, EPfTileEdit Edit, bool RealTime)
{
	if(!PfEditorInRange(X, Y, Bot.m_MapWidth, Bot.m_MapHeight))
		return;
	if(Edit == EPfTileEdit::AddFinish && !Bot.PfTileCanBeCustomFinish(X, Y))
		return;
	const bool Add = Edit == EPfTileEdit::AddForbidden || Edit == EPfTileEdit::AddFinish;
	const bool Finish = Edit == EPfTileEdit::AddFinish || Edit == EPfTileEdit::RemoveFinish;
	const vec2 Center(X * 32.0f + 16.0f, Y * 32.0f + 16.0f);
	const bool Inside = X >= 0 && Y >= 0 && X < Bot.m_MapWidth && Y < Bot.m_MapHeight;
	const int Index = Inside ? Y * Bot.m_MapWidth + X : -1;
	struct SLayer
	{
		unsigned char *m_pGrid;
		std::vector<vec2> &m_vCenters;
	};
	SLayer Forbidden{RealTime ? Bot.m_pRtForbiddenGrid : Bot.m_pForbiddenGrid, RealTime ? Bot.m_RtPfForbiddenTiles : Bot.m_PfForbiddenTiles};
	SLayer Goal{RealTime ? Bot.m_pRtCustomFinishGrid : Bot.m_pCustomFinishGrid, RealTime ? Bot.m_RtPfCustomFinishTiles : Bot.m_PfCustomFinishTiles};
	SLayer &Selected = Finish ? Goal : Forbidden;
	if(Inside && !Selected.m_pGrid)
		return;
	const bool Present = Inside ? Selected.m_pGrid[Index] != 0 :
				      std::find(Selected.m_vCenters.begin(), Selected.m_vCenters.end(), Center) != Selected.m_vCenters.end();
	if(Present == Add)
		return;
	if(!RealTime)
		Bot.PfEditorBeginChange();
	SLayer &Erase = !Add ? Selected : (Finish ? Forbidden : Goal);
	if(!Inside || (Erase.m_pGrid && Erase.m_pGrid[Index]))
	{
		if(Inside)
			Erase.m_pGrid[Index] = 0;
		const auto It = std::find(Erase.m_vCenters.begin(), Erase.m_vCenters.end(), Center);
		if(It != Erase.m_vCenters.end())
			Erase.m_vCenters.erase(It);
	}
	if(Add)
	{
		if(Inside)
			Selected.m_pGrid[Index] = 1;
		Selected.m_vCenters.push_back(Center);
	}
	if(RealTime)
		Bot.RtPfAfterEditorChange();
	else
		Bot.PfEditorEndChange();
}

void CBotNet::PfAddForbiddenTile(int tx, int ty)
{
	PfEditTile(*this, tx, ty, EPfTileEdit::AddForbidden, false);
}

void CBotNet::PfRemoveForbiddenTile(int tx, int ty)
{
	PfEditTile(*this, tx, ty, EPfTileEdit::RemoveForbidden, false);
}

void CBotNet::PfAddCustomFinishTile(int tx, int ty)
{
	PfEditTile(*this, tx, ty, EPfTileEdit::AddFinish, false);
}

void CBotNet::PfRemoveCustomFinishTile(int tx, int ty)
{
	PfEditTile(*this, tx, ty, EPfTileEdit::RemoveFinish, false);
}

void CBotNet::RtPfAddForbiddenTile(int tx, int ty)
{
	PfEditTile(*this, tx, ty, EPfTileEdit::AddForbidden, true);
}

void CBotNet::RtPfRemoveForbiddenTile(int tx, int ty)
{
	PfEditTile(*this, tx, ty, EPfTileEdit::RemoveForbidden, true);
}

void CBotNet::RtPfAddCustomFinishTile(int tx, int ty)
{
	PfEditTile(*this, tx, ty, EPfTileEdit::AddFinish, true);
}

void CBotNet::RtPfRemoveCustomFinishTile(int tx, int ty)
{
	PfEditTile(*this, tx, ty, EPfTileEdit::RemoveFinish, true);
}

void CBotNet::PfClearForbiddenTiles()
{
	if(m_PfForbiddenTiles.empty())
		return;
	PfEditorBeginChange();
	if(m_pForbiddenGrid)
		mem_zero(m_pForbiddenGrid, (size_t)m_MapWidth * m_MapHeight);
	m_PfForbiddenTiles.clear();
	PfEditorEndChange();
}

void CBotNet::PfClearCustomFinishTiles()
{
	if(m_PfCustomFinishTiles.empty())
		return;
	PfEditorBeginChange();
	if(m_pCustomFinishGrid)
		mem_zero(m_pCustomFinishGrid, (size_t)m_MapWidth * m_MapHeight);
	m_PfCustomFinishTiles.clear();
	PfEditorEndChange();
}

void CBotNet::UpdatePfTileEditor()
{
	if(m_PfEditorMode == 0)
	{
		m_PfEditCleaned = false;
		return;
	}
	CGameClient *pGame = GameClient();
	if(pGame && !m_PfEditCleaned)
	{
		CNetObj_PlayerInput &In = pGame->m_Controls.m_aInputData[g_Config.m_ClDummy];
		In.m_Fire &= ~1;
		In.m_Hook = 0;
		m_PfEditCleaned = true;
	}
	if(g_Config.m_ClClickGui != 0)
		return;
	if(!pGame || pGame->m_Menus.IsActive())
		return;
	bool lmb = Input()->KeyIsPressed(KEY_MOUSE_1) || m_PfEditFireHeld;
	bool rmb = Input()->KeyIsPressed(KEY_MOUSE_2) || m_PfEditHookHeld;
	if(!m_MapGridLoaded)
		LoadMapGrid();
	if(!m_MapGridLoaded || !m_pForbiddenGrid || !m_pCustomFinishGrid)
		return;
	vec2 cam = pGame->m_Camera.m_Center;
	vec2 aim = cam + (pGame->m_Controls.m_aTargetPos[g_Config.m_ClDummy] - cam) * pGame->m_Camera.m_Zoom;
	int tx = (int)floorf(aim.x / 32.0f);
	int ty = (int)floorf(aim.y / 32.0f);
	if(m_PfEditorMode == 1)
	{
		if(lmb && !rmb)
			PfAddForbiddenTile(tx, ty);
		else if(rmb && !lmb)
			PfRemoveForbiddenTile(tx, ty);
	}
	else if(m_PfEditorMode == 2)
	{
		if(rmb && !lmb)
			PfRemoveCustomFinishTile(tx, ty);
		else if(lmb && !rmb)
			PfAddCustomFinishTile(tx, ty);
	}
}

void CBotNet::RenderPfTileEditor()
{
	if(!m_MapGridLoaded)
		return;
	if(m_PfEditorMode == 0 && m_PfForbiddenTiles.empty() && m_PfCustomFinishTiles.empty())
		return;
	CGameClient *pGame = GameClient();
	if(!pGame)
		return;
	Graphics()->MapScreenToInterface(pGame->m_Camera.m_Center.x, pGame->m_Camera.m_Center.y, pGame->m_Camera.m_Zoom);
	float alpha = KxLineAlpha(KX_LINE_PATHFINDER);
	int lineSize = KxLineSize(KX_LINE_PATHFINDER);
	float halfWidth = 0.5f + (float)(lineSize - 1) * 0.25f;
	vec2 cam = pGame->m_Camera.m_Center;
	float zoom = pGame->m_Camera.m_Zoom;
	float viewHalfW = zoom * (float)Graphics()->ScreenWidth() * 0.5f + 64.0f;
	float viewHalfH = zoom * (float)Graphics()->ScreenHeight() * 0.5f + 64.0f;
	Graphics()->TextureClear();
	Graphics()->QuadsBegin();
	Graphics()->SetColor(0.85f, 0.15f, 0.15f, alpha * 0.5f);
	for(const vec2 &t : m_PfForbiddenTiles)
	{
		if(t.x < cam.x - viewHalfW || t.x > cam.x + viewHalfW || t.y < cam.y - viewHalfH || t.y > cam.y + viewHalfH)
			continue;
		IGraphics::CFreeformItem Quad(
			t.x - 16.0f, t.y - 16.0f, t.x + 16.0f, t.y - 16.0f,
			t.x - 16.0f, t.y + 16.0f, t.x + 16.0f, t.y + 16.0f);
		Graphics()->QuadsDrawFreeform(&Quad, 1);
	}
	Graphics()->SetColor(0.20f, 0.85f, 0.30f, alpha * 0.5f);
	for(const vec2 &t : m_PfCustomFinishTiles)
	{
		if(t.x < cam.x - viewHalfW || t.x > cam.x + viewHalfW || t.y < cam.y - viewHalfH || t.y > cam.y + viewHalfH)
			continue;
		IGraphics::CFreeformItem Quad(
			t.x - 16.0f, t.y - 16.0f, t.x + 16.0f, t.y - 16.0f,
			t.x - 16.0f, t.y + 16.0f, t.x + 16.0f, t.y + 16.0f);
		Graphics()->QuadsDrawFreeform(&Quad, 1);
	}
	Graphics()->QuadsEnd();
	if(m_PfEditorMode != 0)
	{
		vec2 aim = cam + (pGame->m_Controls.m_aTargetPos[g_Config.m_ClDummy] - cam) * zoom;
		int tx = (int)floorf(aim.x / 32.0f);
		int ty = (int)floorf(aim.y / 32.0f);
		if(PfEditorInRange(tx, ty, m_MapWidth, m_MapHeight) &&
			(m_PfEditorMode == 1 || PfTileCanBeCustomFinish(tx, ty)))
		{
			float x0 = tx * 32.0f;
			float y0 = ty * 32.0f;
			float x1 = x0 + 32.0f;
			float y1 = y0 + 32.0f;
			float r = (m_PfEditorMode == 1) ? 0.95f : 0.25f;
			float g = (m_PfEditorMode == 1) ? 0.20f : 0.95f;
			float b = (m_PfEditorMode == 1) ? 0.20f : 0.35f;
			if(lineSize > 0)
			{
				Graphics()->QuadsBegin();
				Graphics()->SetColor(r, g, b, alpha);
				IGraphics::CFreeformItem E0(x0 - halfWidth, y0 - halfWidth, x1 + halfWidth, y0 - halfWidth, x0 - halfWidth, y0 + halfWidth, x1 + halfWidth, y0 + halfWidth);
				Graphics()->QuadsDrawFreeform(&E0, 1);
				IGraphics::CFreeformItem E1(x0 - halfWidth, y1 - halfWidth, x1 + halfWidth, y1 - halfWidth, x0 - halfWidth, y1 + halfWidth, x1 + halfWidth, y1 + halfWidth);
				Graphics()->QuadsDrawFreeform(&E1, 1);
				IGraphics::CFreeformItem E2(x0 - halfWidth, y0 - halfWidth, x0 + halfWidth, y0 - halfWidth, x0 - halfWidth, y1 + halfWidth, x0 + halfWidth, y1 + halfWidth);
				Graphics()->QuadsDrawFreeform(&E2, 1);
				IGraphics::CFreeformItem E3(x1 - halfWidth, y0 - halfWidth, x1 + halfWidth, y0 - halfWidth, x1 - halfWidth, y1 + halfWidth, x1 + halfWidth, y1 + halfWidth);
				Graphics()->QuadsDrawFreeform(&E3, 1);
				Graphics()->QuadsEnd();
			}
			else
			{
				Graphics()->LinesBegin();
				Graphics()->SetColor(r, g, b, alpha);
				IGraphics::CLineItem L0(x0, y0, x1, y0);
				IGraphics::CLineItem L1(x1, y0, x1, y1);
				IGraphics::CLineItem L2(x1, y1, x0, y1);
				IGraphics::CLineItem L3(x0, y1, x0, y0);
				Graphics()->LinesDraw(&L0, 1);
				Graphics()->LinesDraw(&L1, 1);
				Graphics()->LinesDraw(&L2, 1);
				Graphics()->LinesDraw(&L3, 1);
				Graphics()->LinesEnd();
			}
		}
	}
}

// =========================================================
// PATH RENDERING
// =========================================================

void CBotNet::RenderPfSearchPreview(const TPfPreviewFrames &Frames, bool ShowBranches, bool ShowAttempt, float Alpha, int Played)
{
	if(!Frames.front() || Alpha <= 0.f)
		return;
	const auto &vAttempt = Frames.front()->m_vAttempt;
	if(!ShowBranches && (!ShowAttempt || vAttempt.empty()))
		return;
	CScreenRect View = Graphics()->GetScreen();
	View.Expand(6.f);
	const auto Visible = [&](vec2 A, vec2 B) {
		return std::max(A.x, B.x) >= View.m_TopLeft.x && std::min(A.x, B.x) <= View.m_BottomRight.x &&
		       std::max(A.y, B.y) >= View.m_TopLeft.y && std::min(A.y, B.y) <= View.m_BottomRight.y;
	};
	if(ShowBranches)
	{
		const double Now = PfNowSec();
		const double Lifetime = Frames.size() * SPfSearchPreview::INTERVAL_MS / 1000.0;
		for(const auto &pFrame : Frames)
		{
			if(!pFrame || Now - pFrame->m_Time >= Lifetime)
				break;
			if(pFrame->m_vBranches.empty())
				continue;
			const float Fade = 1.f - float((Now - pFrame->m_Time) / Lifetime);
			IGraphics::CLineItemBatch Batch;
			Graphics()->LinesBatchBegin(&Batch);
			Graphics()->SetColor(0.38f, 0.84f, 1.f, Alpha * 0.38f * Fade * Fade);
			for(const auto &[A, B] : pFrame->m_vBranches)
			{
				if(!Visible(A, B))
					continue;
				const IGraphics::CLineItem Line(A, B);
				Graphics()->LinesBatchDraw(&Batch, &Line, 1);
			}
			Graphics()->LinesBatchEnd(&Batch);
		}
	}
	if(!ShowAttempt || size_t(Played) + 1 >= vAttempt.size())
		return;
	// Draw below the verified path. Highlight the moving end even where both
	// lines coincide, without confusing this candidate with the playable route.
	Graphics()->QuadsBegin();
	Graphics()->SetColor(1.f, 0.65f, 0.17f, Alpha * 0.78f);
	for(size_t i = size_t(Played) + 1; i < vAttempt.size(); ++i)
	{
		const vec2 A = vAttempt[i - 1], B = vAttempt[i];
		if(A == B || !Visible(A, B) || distance(A, B) >= 256.f)
			continue;
		const vec2 Dir = normalize(B - A);
		const vec2 Perp(Dir.y, -Dir.x);
		const IGraphics::CFreeformItem Quad(A - Perp, A + Perp, B - Perp, B + Perp);
		Graphics()->QuadsDrawFreeform(&Quad, 1);
	}
	IGraphics::CQuadItem Tip(vAttempt.back(), vec2(9.f, 9.f));
	Graphics()->QuadsDraw(&Tip, 1);
	Graphics()->QuadsEnd();
}

void CBotNet::RenderPathfinderPath()
{
	const bool Searching = m_PfState == PF_STATE_RUNNING && !m_PfUseExactGoal;
	m_aPfWantBranches[0].store(Searching && g_Config.m_KxPfShowBranches, std::memory_order_relaxed);
	const auto Frames = Searching ? PfGetSearchPreview(false) : TPfPreviewFrames{};
	std::shared_ptr<const std::vector<SPfRaceTrack>> pTracks;
	{
		std::unique_lock<std::mutex> lock(m_PfDataMutex, std::try_to_lock);
		if(lock.owns_lock())
		{
			pTracks = m_pPfRaceTracks;
			if(!pTracks)
			{
				m_PfVPathRender = m_PfVPath;
				m_PfVHookSegsRender = m_PfVHookSegs;
			}
			else
			{
				m_PfVPathRender.clear();
				m_PfVHookSegsRender.clear();
			}
		}
	}
	const auto &vPath = m_PfVPathRender;
	const auto &vHookSegs = m_PfVHookSegsRender;
	if(pTracks ? pTracks->empty() : vPath.empty())
		return;
	const size_t Players = pTracks ? pTracks->size() : 1;
	const size_t Positions = pTracks ? pTracks->front().m_vFrames.size() + 1 : vPath.size();
	const auto Position = [&](size_t Player, size_t Tick) {
		if(!pTracks)
			return vPath[Tick];
		const auto &Track = (*pTracks)[Player];
		return Tick ? Track.m_vFrames[Tick - 1].m_Pos : Track.m_Start.m_Pos;
	};

	CGameClient *pGame = GameClient();
	if(!pGame)
		return;

	const bool tasHasRun = GameClient()->m_Tas.HasRun(m_PfFullInputs);

	// CBotNet renders before the map renderer sets up the world projection —
	// set it explicitly so the trajectory lands in world space.
	Graphics()->MapScreenToInterface(pGame->m_Camera.m_Center.x, pGame->m_Camera.m_Center.y, pGame->m_Camera.m_Zoom);

	Graphics()->TextureClear();

	ColorRGBA BaseColor = ColorRGBA(KxLineColor(KX_LINE_PATHFINDER), true);
	float ConfigAlpha = KxLineAlpha(KX_LINE_PATHFINDER);
	int LineSize = KxLineSize(KX_LINE_PATHFINDER);

	// Only the start point exists — draw a small marker so the user sees the
	// pathfinder is active but has not produced a chunk yet.
	if(Positions == 1)
	{
		Graphics()->QuadsBegin();
		Graphics()->SetColor(BaseColor.r, BaseColor.g, BaseColor.b, ConfigAlpha);
		for(size_t Player = 0; Player < Players; ++Player)
		{
			const vec2 p = Position(Player, 0);
			const float s = 8.0f;
			IGraphics::CFreeformItem Quad(
				p.x - s, p.y - s, p.x + s, p.y - s,
				p.x - s, p.y + s, p.x + s, p.y + s);
			Graphics()->QuadsDrawFreeform(&Quad, 1);
		}
		Graphics()->QuadsEnd();
		return;
	}

	// Flow field arrows (vector arrows pointing toward the finish).
	if(g_Config.m_KxPfShowField && m_PfFlowField && m_MapWidth > 0 && m_MapHeight > 0)
	{
		float halfTilesW = pGame->m_Camera.m_Zoom * (float)Graphics()->ScreenWidth() / 64.0f + 1.0f;
		float halfTilesH = pGame->m_Camera.m_Zoom * (float)Graphics()->ScreenHeight() / 64.0f + 1.0f;
		int camTX = (int)(pGame->m_Camera.m_Center.x / 32.0f);
		int camTY = (int)(pGame->m_Camera.m_Center.y / 32.0f);
		int tx0 = pf_clamp(camTX - (int)halfTilesW, 0, m_MapWidth - 1);
		int ty0 = pf_clamp(camTY - (int)halfTilesH, 0, m_MapHeight - 1);
		int tx1 = pf_clamp(camTX + (int)halfTilesW, 0, m_MapWidth - 1);
		int ty1 = pf_clamp(camTY + (int)halfTilesH, 0, m_MapHeight - 1);
		Graphics()->LinesBegin();
		Graphics()->SetColor(BaseColor.r, BaseColor.g, BaseColor.b, ConfigAlpha * 0.3f);
		for(int ty = ty0; ty <= ty1; ty++)
		{
			for(int tx = tx0; tx <= tx1; tx++)
			{
				float fd = m_PfFlowField[ty * m_MapWidth + tx];
				if(fd >= 1e17f || fd == 0.0f)
					continue;

				// Gradient direction (360°). Unreachable neighbors are treated as
				// equal so walls don't create a spurious away-from-wall component.
				float fdx_m = (tx > 0) ? m_PfFlowField[ty * m_MapWidth + (tx - 1)] : fd;
				float fdx_p = (tx < m_MapWidth - 1) ? m_PfFlowField[ty * m_MapWidth + (tx + 1)] : fd;
				float fdy_m = (ty > 0) ? m_PfFlowField[(ty - 1) * m_MapWidth + tx] : fd;
				float fdy_p = (ty < m_MapHeight - 1) ? m_PfFlowField[(ty + 1) * m_MapWidth + tx] : fd;
				if(fdx_m >= 1e17f) fdx_m = fd;
				if(fdx_p >= 1e17f) fdx_p = fd;
				if(fdy_m >= 1e17f) fdy_m = fd;
				if(fdy_p >= 1e17f) fdy_p = fd;

				float gx = fdx_m - fdx_p;
				float gy = fdy_m - fdy_p;
				float glen = sqrtf(gx * gx + gy * gy);
				if(glen < 0.001f)
					continue;
				vec2 dir = vec2(gx / glen, gy / glen);

				float cx = tx * 32.0f + 16.0f;
				float cy = ty * 32.0f + 16.0f;
				float half = 6.0f;
				vec2 start = vec2(cx, cy) - dir * half;
				vec2 end = vec2(cx, cy) + dir * half;
				vec2 perp = vec2(-dir.y, dir.x) * 4.0f;
				vec2 arrowBack = end - dir * 5.0f;

				IGraphics::CLineItem Main(start.x, start.y, end.x, end.y);
				Graphics()->LinesDraw(&Main, 1);
				IGraphics::CLineItem A1(end.x, end.y, arrowBack.x + perp.x, arrowBack.y + perp.y);
				Graphics()->LinesDraw(&A1, 1);
				IGraphics::CLineItem A2(end.x, end.y, arrowBack.x - perp.x, arrowBack.y - perp.y);
				Graphics()->LinesDraw(&A2, 1);
			}
		}
		Graphics()->LinesEnd();
	}

	RenderPfSearchPreview(Frames, g_Config.m_KxPfShowBranches, !tasHasRun && g_Config.m_KxPfShowPath, ConfigAlpha);

	// All tracks belong to one immutable replay, including their initial hook state.
	const float HalfWidth = 0.5f + (float)(LineSize - 1) * 0.25f;
	CScreenRect View = Graphics()->GetScreen();
	View.Expand(HalfWidth + 1.0f);
	const auto Visible = [&](vec2 A, vec2 B) {
		return std::max(A.x, B.x) >= View.m_TopLeft.x && std::min(A.x, B.x) <= View.m_BottomRight.x &&
			std::max(A.y, B.y) >= View.m_TopLeft.y && std::min(A.y, B.y) <= View.m_BottomRight.y;
	};
	const auto Draw = [&](vec2 A, vec2 B) {
		if(LineSize > 0)
		{
			const vec2 Dir = normalize(B - A);
			const vec2 Perp = vec2(Dir.y, -Dir.x) * HalfWidth;
			IGraphics::CFreeformItem Quad(A.x - Perp.x, A.y - Perp.y, A.x + Perp.x, A.y + Perp.y,
				B.x - Perp.x, B.y - Perp.y, B.x + Perp.x, B.y + Perp.y);
			Graphics()->QuadsDrawFreeform(&Quad, 1);
		}
		else
		{
			IGraphics::CLineItem Line(A, B);
			Graphics()->LinesDraw(&Line, 1);
		}
	};

	auto fnSpeedColor = [](float speed) -> ColorRGBA {
		const float MAX_SPEED = 30.0f;
		float t = std::clamp(speed / MAX_SPEED, 0.0f, 1.0f);
		float hue = t * 300.0f;
		return color_cast<ColorRGBA>(ColorHSLA(hue / 360.0f, 1.0f, 0.5f, true));
	};

	if(!tasHasRun && (g_Config.m_KxPfShowHooks || g_Config.m_KxPfShowPath))
	{
		if(LineSize > 0)
			Graphics()->QuadsBegin();
		else
			Graphics()->LinesBegin();
		if(g_Config.m_KxPfShowHooks)
		{
			Graphics()->SetColor(0.2f, 0.4f, 1.0f, ConfigAlpha);
			if(pTracks)
			{
				for(const auto &Track : *pTracks)
				{
					int Previous = Track.m_Start.m_HookState;
					for(const auto &Frame : Track.m_vFrames)
					{
						if(Frame.m_HookState == HOOK_GRABBED && Previous != HOOK_GRABBED &&
							Frame.m_Pos != Frame.m_HookPos && Visible(Frame.m_Pos, Frame.m_HookPos))
							Draw(Frame.m_Pos, Frame.m_HookPos);
						Previous = Frame.m_HookState;
					}
				}
			}
			else
			{
				for(const auto &Seg : vHookSegs)
					if(Seg.teePos != Seg.hookPos && Visible(Seg.teePos, Seg.hookPos))
						Draw(Seg.teePos, Seg.hookPos);
			}
		}
		for(size_t Player = 0; g_Config.m_KxPfShowPath && Player < Players; ++Player)
		{
			for(size_t i = 1; i < Positions; ++i)
			{
				const vec2 A = Position(Player, i - 1), B = Position(Player, i);
				if(A == B || !Visible(A, B))
					continue;
				if(g_Config.m_KxPfShowSpeed)
				{
					const auto End = fnSpeedColor(distance(A, B)).WithAlpha(ConfigAlpha);
					if(LineSize > 0)
					{
						const auto Start = i > 1 ? fnSpeedColor(distance(Position(Player, i - 2), A)).WithAlpha(ConfigAlpha) : End;
						Graphics()->SetColor4(Start, Start, End, End);
					}
					else
						Graphics()->SetColor(End);
				}
				else
				{
					ColorRGBA Color(KxLineColorAt(KX_LINE_PATHFINDER, (int)i - 1), true);
					if(Player && !KxLineForceColor(KX_LINE_PATHFINDER))
					{
						auto Hsl = color_cast<ColorHSLA>(Color);
						Hsl.h = std::fmod(Hsl.h + Player * 0.618034f, 1.0f);
						Hsl.s = std::max(Hsl.s, 0.65f);
						Hsl.l = std::clamp(Hsl.l, 0.4f, 0.65f);
						Color = color_cast<ColorRGBA>(Hsl);
					}
					Graphics()->SetColor(Color.WithAlpha(ConfigAlpha));
				}
				Draw(A, B);
			}
		}
		if(LineSize > 0)
			Graphics()->QuadsEnd();
		else
			Graphics()->LinesEnd();
	}

	if(m_PfState == PF_STATE_RUNNING && Positions >= 2)
	{
		const auto *pAttempt = Frames.front() && Frames.front()->m_vAttempt.size() >= 2 ? &Frames.front()->m_vAttempt : nullptr;
		vec2 tip = pAttempt ? pAttempt->back() : Position(0, Positions - 1);
		vec2 Dir = tip - (pAttempt ? (*pAttempt)[pAttempt->size() - 2] : Position(0, Positions - 2));
		float Len = length(Dir);
		if(Len > 0.001f)
		{
			Dir /= Len;
			GameClient()->m_Effects.SmokeTrail(tip, Dir * -10.0f, ConfigAlpha, 0.0f);
			if(GameClient()->m_GameSkin.m_aSpriteWeaponProjectiles[WEAPON_GRENADE].IsValid())
			{
				static float s_GrenadeTime = 0.0f;
				static float s_GrenadeLastLocalTime = LocalTime();
				s_GrenadeTime += (LocalTime() - s_GrenadeLastLocalTime) * GameClient()->GetAnimationPlaybackSpeed();
				s_GrenadeLastLocalTime = LocalTime();
				Graphics()->TextureSet(GameClient()->m_GameSkin.m_aSpriteWeaponProjectiles[WEAPON_GRENADE]);
				Graphics()->SetColor(1.0f, 1.0f, 1.0f, ConfigAlpha);
				Graphics()->QuadsBegin();
				Graphics()->QuadsSetSubset(0, 0, 1, 1);
				Graphics()->QuadsSetRotation(s_GrenadeTime * pi * 2 * 2);
				IGraphics::CQuadItem Quad(tip.x, tip.y, 32.0f, 32.0f);
				Graphics()->QuadsDraw(&Quad, 1);
				Graphics()->QuadsEnd();
				Graphics()->QuadsSetRotation(0);
			}
		}
	}
}

void CBotNet::PfSpectateStart()
{
	m_PfSpecFollow = true;
	m_PfSpecWasInSpec = false;
	m_PfSpecCamInit = false;
	m_PfSpecCamPos = vec2(0.0f, 0.0f);
	if(!GameClient()->m_Snap.m_SpecInfo.m_Active)
		GameClient()->m_Chat.SendChat(0, "/pause");
}

void CBotNet::PfSpectateStop()
{
	PfSpectateReset();
	GameClient()->m_Chat.SendChat(0, "/pause");
}

void CBotNet::PfSpectateReset()
{
	m_PfSpecFollow = false;
	m_PfSpecWasInSpec = false;
	m_PfSpecCamInit = false;
}

bool CBotNet::PfSpectateUpdateCamera(vec2 &outCamPos)
{
	if(!m_PfSpecFollow)
		return false;
	if(m_PfState != PF_STATE_RUNNING)
	{
		PfSpectateReset();
		return false;
	}
	CGameClient *pGame = GameClient();
	if(!pGame)
	{
		PfSpectateReset();
		return false;
	}
	const bool InSpec = pGame->m_Snap.m_SpecInfo.m_Active;
	if(InSpec)
		m_PfSpecWasInSpec = true;
	else if(m_PfSpecWasInSpec)
	{
		PfSpectateReset();
		return false;
	}
	if(!InSpec)
		return false;

	vec2 tip;
	bool hasTip = false;
	const auto Frames = PfGetSearchPreview(false);
	if(Frames.front() && !Frames.front()->m_vAttempt.empty())
	{
		tip = Frames.front()->m_vAttempt.back();
		hasTip = true;
	}
	else
	{
		std::unique_lock<std::mutex> lock(m_PfDataMutex, std::try_to_lock);
		if(lock.owns_lock() && m_PfVPath.size() >= 2)
		{
			tip = m_PfVPath[m_PfVPath.size() - 1];
			hasTip = true;
		}
	}
	if(hasTip)
	{
		if(!m_PfSpecCamInit)
		{
			m_PfSpecCamPos = tip;
			m_PfSpecCamInit = true;
		}
		else
		{
			const vec2 Delta = tip - m_PfSpecCamPos;
			const float dist = length(Delta);
			float dt = Client()->RenderFrameTime();
			dt = std::clamp(dt, 0.001f, 0.05f);
			const float MaxSpeed = 2500.0f;
			const float EaseRate = 3.0f;
			float Step = dist * (1.0f - std::exp(-EaseRate * dt));
			if(Step > MaxSpeed * dt)
				Step = MaxSpeed * dt;
			if(dist <= Step)
				m_PfSpecCamPos = tip;
			else
				m_PfSpecCamPos += Delta * (Step / dist);
		}
	}
	if(!m_PfSpecCamInit)
		return false;
	outCamPos = m_PfSpecCamPos;
	return true;
}
