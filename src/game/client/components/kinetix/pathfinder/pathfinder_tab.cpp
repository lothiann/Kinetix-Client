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
	m_PfVBranchCache.clear();
	m_PfVBranchBuilt = 0;
	m_PfARefined = false;
	m_PfARefinedInputs.clear();
	m_PfARefinedPath.clear();
	m_PfARefinedSegs.clear();
	m_PfAGoalIdx = -1;
	m_PfAStarted = false;
	m_PfAPathReady = false;
	m_PfAExpandCount = 0;
	m_PfFullInputs.clear();
	m_PfFullInputsIdx = 0;
	m_PfUiBestDone = 0;
	m_PfUiBestTotal = 0;
}

// Start a fresh search from the active player's predicted state.
void CBotNet::PfResetRun()
{
	CGameClient *pGame = GameClient();
	if(!pGame || !pGame->m_Snap.m_pLocalInfo)
	{
		dbg_msg("pathfinder", "PfResetRun: no game or no local info");
		return;
	}
	const int LocalID = pGame->m_Snap.m_LocalClientId;
	if(LocalID < 0)
	{
		dbg_msg("pathfinder", "PfResetRun: no local client id");
		return;
	}
	CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(LocalID);
	if(!pChar)
	{
		dbg_msg("pathfinder", "PfResetRun: no predicted character");
		return;
	}
	(void)PfResetRunForDummy(pChar->GetCore().m_Pos, LocalID);
}

// v6.18: the very same tab solver, rooted at an arbitrary client. Used by TAS
// real-world preparation to walk a real dummy from its current position to the
// recorded start position. No helpers / Real-Time Pathfinder code involved.
bool CBotNet::PfResetRunForDummy(vec2 Start, int ClientId)
{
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
	m_PfBaseWorld->CopyWorld(&pGame->m_PredictedWorld);
	m_PfLocalID = ClientId;

	PfThreadStart();
	m_PfAStarted = true;
	return true;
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
	for(const vec2 &fp : vSources)
	{
		int tx = (int)(fp.x / 32.0f);
		int ty = (int)(fp.y / 32.0f);
		if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
			continue;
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
		int scx = (int)(fp.x / 8.0f);
		int scy = (int)(fp.y / 8.0f);
		if(scx < 0 || scy < 0 || scx >= m_PfScoreFieldW || scy >= m_PfScoreFieldH)
			continue;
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

	if(result == 1 && !PfEffortFreezeSupport()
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
		bool allowFrozen = PfEffortFreezeSupport();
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

bool CBotNet::PfTileCanBeCustomFinish(int tx, int ty)
{
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
		return false;
	int idx = ty * m_MapWidth + tx;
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

void CBotNet::PfAddForbiddenTile(int tx, int ty)
{
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight || !m_pForbiddenGrid)
		return;
	int idx = ty * m_MapWidth + tx;
	if(m_pForbiddenGrid[idx])
		return;
	PfEditorBeginChange();
	if(m_pCustomFinishGrid && m_pCustomFinishGrid[idx])
	{
		m_pCustomFinishGrid[idx] = 0;
		vec2 c(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f);
		for(size_t i = 0; i < m_PfCustomFinishTiles.size(); i++)
		{
			if(m_PfCustomFinishTiles[i].x == c.x && m_PfCustomFinishTiles[i].y == c.y)
			{
				m_PfCustomFinishTiles.erase(m_PfCustomFinishTiles.begin() + i);
				break;
			}
		}
	}
	m_pForbiddenGrid[idx] = 1;
	m_PfForbiddenTiles.push_back(vec2(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f));
	PfEditorEndChange();
}

void CBotNet::PfRemoveForbiddenTile(int tx, int ty)
{
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight || !m_pForbiddenGrid)
		return;
	int idx = ty * m_MapWidth + tx;
	if(!m_pForbiddenGrid[idx])
		return;
	PfEditorBeginChange();
	m_pForbiddenGrid[idx] = 0;
	vec2 c(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f);
	for(size_t i = 0; i < m_PfForbiddenTiles.size(); i++)
	{
		if(m_PfForbiddenTiles[i].x == c.x && m_PfForbiddenTiles[i].y == c.y)
		{
			m_PfForbiddenTiles.erase(m_PfForbiddenTiles.begin() + i);
			break;
		}
	}
	PfEditorEndChange();
}

void CBotNet::PfAddCustomFinishTile(int tx, int ty)
{
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight || !m_pCustomFinishGrid)
		return;
	int idx = ty * m_MapWidth + tx;
	if(m_pCustomFinishGrid[idx])
		return;
	PfEditorBeginChange();
	if(m_pForbiddenGrid && m_pForbiddenGrid[idx])
	{
		m_pForbiddenGrid[idx] = 0;
		vec2 c(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f);
		for(size_t i = 0; i < m_PfForbiddenTiles.size(); i++)
		{
			if(m_PfForbiddenTiles[i].x == c.x && m_PfForbiddenTiles[i].y == c.y)
			{
				m_PfForbiddenTiles.erase(m_PfForbiddenTiles.begin() + i);
				break;
			}
		}
	}
	m_pCustomFinishGrid[idx] = 1;
	m_PfCustomFinishTiles.push_back(vec2(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f));
	PfEditorEndChange();
}

void CBotNet::PfRemoveCustomFinishTile(int tx, int ty)
{
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight || !m_pCustomFinishGrid)
		return;
	int idx = ty * m_MapWidth + tx;
	if(!m_pCustomFinishGrid[idx])
		return;
	PfEditorBeginChange();
	m_pCustomFinishGrid[idx] = 0;
	vec2 c(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f);
	for(size_t i = 0; i < m_PfCustomFinishTiles.size(); i++)
	{
		if(m_PfCustomFinishTiles[i].x == c.x && m_PfCustomFinishTiles[i].y == c.y)
		{
			m_PfCustomFinishTiles.erase(m_PfCustomFinishTiles.begin() + i);
			break;
		}
	}
	PfEditorEndChange();
}

void CBotNet::PfClearForbiddenTiles()
{
	if(m_PfForbiddenTiles.empty() || !m_pForbiddenGrid)
		return;
	PfEditorBeginChange();
	mem_zero(m_pForbiddenGrid, (size_t)m_MapWidth * m_MapHeight);
	m_PfForbiddenTiles.clear();
	PfEditorEndChange();
}

void CBotNet::PfClearCustomFinishTiles()
{
	if(m_PfCustomFinishTiles.empty() || !m_pCustomFinishGrid)
		return;
	PfEditorBeginChange();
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
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
		return;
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
		else if(lmb && !rmb && PfTileCanBeCustomFinish(tx, ty))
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
		if(tx >= 0 && ty >= 0 && tx < m_MapWidth && ty < m_MapHeight &&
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

void CBotNet::RenderPathfinderPath()
{
	{
		std::unique_lock<std::mutex> lock(m_PfDataMutex, std::try_to_lock);
		if(lock.owns_lock())
		{
			m_PfVPathRender = m_PfVPath;
			m_PfVHookSegsRender = m_PfVHookSegs;
		}
	}
	std::vector<vec2> &vPath = m_PfVPathRender;
	std::vector<PfHookSeg> &vHookSegs = m_PfVHookSegsRender;
	if(vPath.empty())
		return;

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
	if(vPath.size() == 1)
	{
		Graphics()->QuadsBegin();
		Graphics()->SetColor(BaseColor.r, BaseColor.g, BaseColor.b, ConfigAlpha);
		vec2 p = vPath[0];
		float s = 8.0f;
		IGraphics::CFreeformItem Quad(
			p.x - s, p.y - s, p.x + s, p.y - s,
			p.x - s, p.y + s, p.x + s, p.y + s);
		Graphics()->QuadsDrawFreeform(&Quad, 1);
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

	// Other branches (semi-transparent). Nodes are immutable after push, so
	// the branch segments are cached incrementally: only nodes appended since
	// the last frame are processed under the data mutex; rendering reads the
	// renderer-owned cache without locking (was a full O(N) rebuild per frame).
	if(g_Config.m_KxPfShowBranches)
	{
		float HalfWidth = 0.5f + (float)(LineSize - 1) * 0.25f;
		{
			std::unique_lock<std::mutex> lock(m_PfDataMutex, std::try_to_lock);
			if(lock.owns_lock())
			{
				const int Total = PfNodeTotal();
				if(m_PfVBranchBuilt <= Total)
				{
					for(int i = m_PfVBranchBuilt; i < Total; i++)
					{
						const AStarNode node = PfNodeGet(i);
						if(node.ParentIdx < 0)
							continue;
						const AStarNode parent = PfNodeGet(node.ParentIdx);
						if(node.PrimIdx == 0)
						{
							for(size_t k = 1; k < node.Traj.size(); k++)
								m_PfVBranchCache.emplace_back(node.Traj[k - 1], node.Traj[k]);
						}
						else
							m_PfVBranchCache.emplace_back(parent.Core.Pos, node.Core.Pos);
					}
					m_PfVBranchBuilt = Total;
				}
			}
		}
		const std::vector<std::pair<vec2, vec2>> &vBranchSegs = m_PfVBranchCache;
		if(!vBranchSegs.empty())
		{
			if(LineSize > 0)
			{
				std::vector<IGraphics::CFreeformItem> vQuads;
				for(const auto &seg : vBranchSegs)
				{
					vec2 Dir = normalize(seg.second - seg.first);
					vec2 Perp = vec2(Dir.y, -Dir.x) * HalfWidth;
					vQuads.emplace_back(
						seg.first.x - Perp.x, seg.first.y - Perp.y,
						seg.first.x + Perp.x, seg.first.y + Perp.y,
						seg.second.x - Perp.x, seg.second.y - Perp.y,
						seg.second.x + Perp.x, seg.second.y + Perp.y);
				}
				Graphics()->QuadsBegin();
				for(size_t i = 0; i < vQuads.size(); i++)
				{
					Graphics()->SetColor(BaseColor.r, BaseColor.g, BaseColor.b, ConfigAlpha * 0.2f);
					Graphics()->QuadsDrawFreeform(&vQuads[i], 1);
				}
				Graphics()->QuadsEnd();
			}
			else
			{
				Graphics()->LinesBegin();
				Graphics()->SetColor(BaseColor.r, BaseColor.g, BaseColor.b, ConfigAlpha * 0.2f);
				for(const auto &seg : vBranchSegs)
				{
					IGraphics::CLineItem Line(seg.first, seg.second);
					Graphics()->LinesDraw(&Line, 1);
				}
				Graphics()->LinesEnd();
			}
		}
	}

	// Hook segments (blue lines) captured per tick along the path.
	if(g_Config.m_KxPfShowHooks && !vHookSegs.empty() && !tasHasRun)
	{
		float HalfWidth = 0.5f + (float)(LineSize - 1) * 0.25f;
		if(LineSize > 0)
		{
			std::vector<IGraphics::CFreeformItem> vQuads;
			for(const auto &seg : vHookSegs)
			{
				vec2 p0 = seg.teePos;
				vec2 p1 = seg.hookPos;
				vec2 d = p1 - p0;
				float len = length(d);
				if(len < 0.001f)
					continue;
				vec2 Dir = d / len;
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
				Graphics()->SetColor(0.2f, 0.4f, 1.0f, ConfigAlpha);
				Graphics()->QuadsDrawFreeform(&vQuads[i], 1);
			}
			Graphics()->QuadsEnd();
		}
		else
		{
			Graphics()->LinesBegin();
			Graphics()->SetColor(0.2f, 0.4f, 1.0f, ConfigAlpha);
			for(const auto &seg : vHookSegs)
			{
				IGraphics::CLineItem Line(seg.teePos, seg.hookPos);
				Graphics()->LinesDraw(&Line, 1);
			}
			Graphics()->LinesEnd();
		}
	}

	// Main path with optional speed gradient (rainbow hue sweep).
	auto fnSpeedColor = [](float speed) -> ColorRGBA {
		const float MAX_SPEED = 30.0f;
		float t = std::clamp(speed / MAX_SPEED, 0.0f, 1.0f);
		float hue = t * 300.0f;
		return color_cast<ColorRGBA>(ColorHSLA(hue / 360.0f, 1.0f, 0.5f, true));
	};

	if(g_Config.m_KxPfShowPath && LineSize > 0 && !tasHasRun)
	{
		float HalfWidth = 0.5f + (float)(LineSize - 1) * 0.25f;
		Graphics()->QuadsBegin();
		for(size_t i = 1; i < vPath.size(); i++)
		{
			vec2 p0 = vPath[i - 1];
			vec2 p1 = vPath[i];
			vec2 Dir = normalize(p1 - p0);
			vec2 Perp = vec2(Dir.y, -Dir.x) * HalfWidth;
			IGraphics::CFreeformItem Quad(
				p0.x - Perp.x, p0.y - Perp.y,
				p0.x + Perp.x, p0.y + Perp.y,
				p1.x - Perp.x, p1.y - Perp.y,
				p1.x + Perp.x, p1.y + Perp.y);

			if(g_Config.m_KxPfShowSpeed)
			{
				float speed0 = (i > 1) ? distance(vPath[i - 2], vPath[i - 1]) : distance(p0, p1);
				float speed1 = distance(p0, p1);
				ColorRGBA c0 = fnSpeedColor(speed0);
				ColorRGBA c1 = fnSpeedColor(speed1);
				Graphics()->SetColor4(
					ColorRGBA(c0.r, c0.g, c0.b, ConfigAlpha),
					ColorRGBA(c0.r, c0.g, c0.b, ConfigAlpha),
					ColorRGBA(c1.r, c1.g, c1.b, ConfigAlpha),
					ColorRGBA(c1.r, c1.g, c1.b, ConfigAlpha));
			}
			else
			{
				ColorRGBA segCol = ColorRGBA(KxLineColorAt(KX_LINE_PATHFINDER, (int)i - 1), true);
				Graphics()->SetColor(segCol.r, segCol.g, segCol.b, ConfigAlpha);
			}
			Graphics()->QuadsDrawFreeform(&Quad, 1);
		}
		Graphics()->QuadsEnd();
	}
	else if(g_Config.m_KxPfShowPath && !tasHasRun)
	{
		Graphics()->LinesBegin();
		for(size_t i = 1; i < vPath.size(); i++)
		{
			if(g_Config.m_KxPfShowSpeed)
			{
				float speed = distance(vPath[i - 1], vPath[i]);
				ColorRGBA c = fnSpeedColor(speed);
				Graphics()->SetColor(c.r, c.g, c.b, ConfigAlpha);
			}
			else
			{
				ColorRGBA segCol = ColorRGBA(KxLineColorAt(KX_LINE_PATHFINDER, (int)i - 1), true);
				Graphics()->SetColor(segCol.r, segCol.g, segCol.b, ConfigAlpha);
			}
			IGraphics::CLineItem Line(vPath[i - 1], vPath[i]);
			Graphics()->LinesDraw(&Line, 1);
		}
		Graphics()->LinesEnd();
	}

	if(m_PfState == PF_STATE_RUNNING && vPath.size() >= 2)
	{
		vec2 tip = vPath[vPath.size() - 1];
		vec2 Dir = tip - vPath[vPath.size() - 2];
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

// =========================================================
// REAL-TIME PATHFINDER — state machine, playback, flow field
// =========================================================
// Single-branch ("kinodynamic", no tree) rolling planner: the worker thread
// in pathfinder.cpp (RtPfThreadWorker) ONLY generates path data (windows of
// simulated physics). This side — the main thread — owns everything else:
// the state machine, the live playback (inputs applied through
// CControls::SnapInput -> ApplyRtPfRealInput), the Reconstruct deviation
// check, the RT-only flow field and rendering.
//
// Thread-safety contract: ALL shared RT variables (m_RtPfInputs /
// m_RtPfPath / m_RtPfHookSegs / m_RtPfPlayIdx / the reproduced history)
// are written only by the main thread. ApplyRtPfRealInput advances the
// cursor once per sent tick. The worker and main thread transfer inputs
// through the mailbox and track buffer occupancy under m_RtPfDataMutex.
// =========================================================

// Join the worker + free the sim world. Main thread only.
void CBotNet::RtPfThreadStop()
{
	if(!m_RtPfThread.joinable())
		return;
	m_RtPfThreadCancel.store(true);
	m_RtPfThread.join();
	m_RtPfThreadRunning.store(false);
	m_RtPfThreadCancel.store(false);
	// worker joined — the sim world belongs to the main thread again
	if(m_RtPfSimWorld)
	{
		delete m_RtPfSimWorld;
		m_RtPfSimWorld = nullptr;
	}
}

// Active finish sources: RT custom finish tiles when painted, natural map finish otherwise.
const std::vector<vec2> &CBotNet::RtPfActiveFinishTiles() const
{
	return m_RtPfCustomFinishTiles.empty() ? m_RtPfFinishTiles : m_RtPfCustomFinishTiles;
}

// Goal test: is the position on an active finish tile? Anywhere in the tile
// counts (the tee's center crossing the tile) — the RT run must reliably
// detect arrival, unlike the tab's half-tile PfIsAtFinishPos quirk.
bool CBotNet::RtPfIsAtFinishPos(const vec2 &Pos) const
{
	for(const vec2 &fp : RtPfActiveFinishTiles())
	{
		const int tx = (int)floorf(fp.x / 32.0f);
		const int ty = (int)floorf(fp.y / 32.0f);
		if((int)floorf(Pos.x / 32.0f) == tx && (int)floorf(Pos.y / 32.0f) == ty)
			return true;
	}
	return false;
}

void CBotNet::RtPfEnsureEditorGrids()
{
	if(!m_MapGridLoaded || m_MapWidth <= 0 || m_MapHeight <= 0)
		return;
	const size_t Size = (size_t)m_MapWidth * (size_t)m_MapHeight;
	if(!m_pRtForbiddenGrid)
	{
		m_pRtForbiddenGrid = new unsigned char[Size];
		mem_zero(m_pRtForbiddenGrid, Size);
	}
	if(!m_pRtCustomFinishGrid)
	{
		m_pRtCustomFinishGrid = new unsigned char[Size];
		mem_zero(m_pRtCustomFinishGrid, Size);
	}
}

// Editor tiles changed: the field is stale; rebuild + re-anchor when running.
void CBotNet::RtPfAfterEditorChange()
{
	if(m_RtPfFlowField)
	{
		delete[] m_RtPfFlowField;
		m_RtPfFlowField = nullptr;
	}
	if(m_RtPfState == 1)
		RtPfResetRun();
}

// Start a fresh real-time run from the live player's predicted state.
void CBotNet::RtPfResetRun()
{
	// join any previous worker first — after this point we own all RT state
	RtPfStop();
	m_RtPfRunMode = pf_clamp(g_Config.m_KxRtPfMode, 0, 3);
	m_RtPfBufferLimit = g_Config.m_KxRtPfFutureLimit ? pf_clamp(g_Config.m_KxRtPfFutureTicks, 1, 300) : 0;
	m_RtPfAStar.Run.Algorithm = pf_clamp(g_Config.m_KxRtPfAlgorithm, 0, 3);
	m_RtPfAStar.Run.Effort = pf_clamp(g_Config.m_KxRtPfEffort, 0, 6);
	m_RtPfAStar.Run.BeamWidth = g_Config.m_KxRtPfBeamWidth;
	m_RtPfAStar.Run.Weight = g_Config.m_KxRtPfAStarWeight;
	m_RtPfAStar.Run.NodeBudget = g_Config.m_KxRtPfNodeBudget;
	static const int s_aRtRheaPopulation[] = {12, 12, 24, 48, 96, 128};
	static const int s_aRtRheaGenerations[] = {5, 5, 10, 10, 10, 15};
	m_RtPfAStar.Run.RheaPopulation = m_RtPfAStar.Run.Effort == 6 ?
		g_Config.m_KxRtPfPopulation : s_aRtRheaPopulation[m_RtPfAStar.Run.Effort];
	m_RtPfAStar.Run.RheaGenerations = m_RtPfAStar.Run.Effort == 6 ?
		g_Config.m_KxRtPfRheaGenerations : s_aRtRheaGenerations[m_RtPfAStar.Run.Effort];
	static const int s_aRtMctsIters[] = {300, 300, 600, 1200, 2400, 4800};
	m_RtPfAStar.Run.MctsIters = s_aRtMctsIters[pf_clamp(m_RtPfAStar.Run.Effort, 0, 5)];
	m_RtPfAStar.Run.HookAngles = m_RtPfAStar.Run.Effort >= 2 ? 32 : 24;
	m_RtPfAStar.Run.FreezeSupport = m_RtPfAStar.Run.Effort == 6 && g_Config.m_KxRtPfFreezeSupport;
	m_RtPfAStar.Run.pCancel = &m_RtPfThreadCancel;
	m_RtPfAStar.Run.pRebuildPending = &m_RtPfRebuildPending;
	m_RtPfAStar.Run.WholeFinishTile = true;

	CGameClient *pGame = GameClient();
	if(!pGame || !pGame->m_Snap.m_pLocalInfo)
	{
		dbg_msg("rtpathfinder", "RtPfResetRun: no game or local info");
		return;
	}
	if(!m_MapGridLoaded)
		LoadMapGrid();
	if(!m_MapGridLoaded)
	{
		dbg_msg("rtpathfinder", "RtPfResetRun: map grid failed to load");
		return;
	}
	const int LocalID = pGame->m_Snap.m_LocalClientId;
	if(LocalID < 0)
	{
		dbg_msg("rtpathfinder", "RtPfResetRun: no local client id");
		return;
	}
	CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(LocalID);
	if(!pChar)
	{
		dbg_msg("rtpathfinder", "RtPfResetRun: no predicted character");
		return;
	}

	RtPfEnsureEditorGrids();
	RtPfComputeFlowField();
	if(m_RtPfRunMode == 0 && RtPfActiveFinishTiles().empty())
	{
		dbg_msg("rtpathfinder", "RtPfResetRun: no finish tiles (paint custom finish tiles or play a map with finish)");
		return;
	}

	// snapshot the predicted world for the worker thread
	if(m_RtPfAStar.Run.Algorithm > 3)
	{
		m_RtPfBaseWorld = new CGameWorld();
		m_RtPfBaseWorld->CopyWorldIsolated(&pGame->m_PredictedWorld);
	}
	m_RtPfLocalID = LocalID;
	m_RtPfAStar.BaseWorld = std::make_unique<CGameWorld>();
	m_RtPfAStar.BaseWorld->CopyWorldIsolated(&pGame->m_PredictedWorld);
	m_RtPfAStar.Run.pSearch = &m_RtPfAStar.Search;
	m_RtPfAStar.Run.pBaseWorld = m_RtPfAStar.BaseWorld.get();
	m_RtPfAStar.Run.ppOwnedSimWorld = &m_RtPfAStar.SimWorld;
	m_RtPfAStar.Run.LocalID = LocalID;
	m_RtPfAStar.Run.pGoalTiles = &m_RtPfAStar.GoalTiles;
	m_RtPfAStar.GoalTiles = RtPfActiveFinishTiles();
	m_RtPfAStar.FlowField.clear();
	if(m_RtPfFlowField && m_MapWidth > 0 && m_MapHeight > 0)
		m_RtPfAStar.FlowField.assign(m_RtPfFlowField, m_RtPfFlowField + (size_t)m_MapWidth * m_MapHeight);
	m_RtPfAStar.ForbiddenGrid.clear();
	m_RtPfAStar.CustomFinishGrid.clear();
	if(m_pRtForbiddenGrid && m_MapWidth > 0 && m_MapHeight > 0)
		m_RtPfAStar.ForbiddenGrid.assign(m_pRtForbiddenGrid, m_pRtForbiddenGrid + (size_t)m_MapWidth * m_MapHeight);
	if(m_pRtCustomFinishGrid && m_MapWidth > 0 && m_MapHeight > 0)
		m_RtPfAStar.CustomFinishGrid.assign(m_pRtCustomFinishGrid, m_pRtCustomFinishGrid + (size_t)m_MapWidth * m_MapHeight);
	m_RtPfAStar.Run.pFlowField = m_RtPfAStar.FlowField.empty() ? nullptr : m_RtPfAStar.FlowField.data();
	m_RtPfAStar.Run.pForbiddenGrid = m_RtPfAStar.ForbiddenGrid.empty() ? nullptr : m_RtPfAStar.ForbiddenGrid.data();
	// A non-null custom-finish grid suppresses native TILE_FINISH checks in
	// simulation. Only pass it when custom finish tiles are actually active.
	m_RtPfAStar.Run.pCustomFinishGrid =
		m_RtPfAStar.CustomFinishGrid.empty() || m_RtPfCustomFinishTiles.empty() ?
			nullptr : m_RtPfAStar.CustomFinishGrid.data();
	m_RtPfAStar.Run.MapWidth = m_MapWidth;
	m_RtPfAStar.Run.MapHeight = m_MapHeight;
	m_RtPfAStar.Run.pExpandCount = &m_RtPfAStar.ExpandCount;
	m_RtPfAStar.Run.pBestH = &m_RtPfAStar.BestH;
	m_RtPfAStar.Run.pRootH = &m_RtPfAStar.RootH;
	m_RtPfAStar.Run.pDataMutex = &m_RtPfAStar.DataMutex;
	m_RtPfAStar.Run.FastSim = 1;
	m_RtPfAStar.Run.ChunkSize = pf_clamp(g_Config.m_KxRtPfChunk, 1, 32);
	m_RtPfAStar.Run.PolishPasses = pf_clamp(g_Config.m_KxRtPfPolish, 0, 8);
	// Live during-search preview: the worker draws the path to its best open
	// node into the RT mailbox (same visual feedback as the Pathfinder tab).
	m_RtPfAStar.Run.pPreviewPath = &m_RtPfPreviewPath;
	m_RtPfAStar.Run.pPreviewMutex = &m_RtPfDataMutex;
	// Live planning: the worker publishes playable prefixes from its best open
	// node straight into the plan, so the tee moves while the search runs.
	m_RtPfAStar.Run.LivePrefix = true;
	m_RtPfAStar.Run.pOwner = this;

	// reset the plan + history on the MAIN thread and post the run's root to
	// the worker (the worker never touches shared RT variables — it only
	// generates path data)
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		m_RtPfInputs.clear();
		m_RtPfPath.clear();
		m_RtPfHookSegs.clear();
		m_RtPfOutInputs.clear();
		m_RtPfOutPath.clear();
		m_RtPfOutSegs.clear();
		m_RtPfOutValid = false;
		m_RtPfOutTruncateTo = -1;
		m_RtPfPreviewPath.clear();
		const CCharacterCore &Core = pChar->GetCore();
		m_RtPfPath.push_back(Core.m_Pos); // path[0] = plan root
		m_RtPfRebuildCore.Pos = Core.m_Pos;
		m_RtPfRebuildCore.Vel = Core.m_Vel;
		m_RtPfRebuildCore.HookState = Core.m_HookState;
		m_RtPfRebuildCore.HookPos = Core.m_HookPos;
		m_RtPfRebuildCore.HookDir = Core.m_HookDir;
		m_RtPfRebuildCore.HookTick = Core.m_HookTick;
		m_RtPfRebuildCore.Jumped = Core.m_Jumped;
		m_RtPfRebuildCore.JumpedTotal = Core.m_JumpedTotal;
		m_RtPfRebuildFreeze = pChar->m_FreezeTime;
		const int Mode = m_RtPfRunMode;
		m_RtPfTargetValid = Mode == 0;
		m_RtPfTargetPoint = Core.m_Pos;
		if(Mode == 1)
		{
			m_RtPfTargetPoint = pGame->m_Controls.m_aTargetPos[g_Config.m_ClDummy];
			m_RtPfTargetValid = true;
		}
		else if(Mode == 3)
		{
			m_RtPfTargetPoint = pGame->m_Camera.m_Center;
			m_RtPfTargetValid = true;
			m_RtPfFreeCamLastCheck = time_get();
		}
		else if(Mode == 2)
		{
			const int WantId = g_Config.m_KxRtPfTargetId;
			if(WantId >= 0 && WantId < MAX_CLIENTS && WantId != LocalID &&
				pGame->m_Snap.m_aCharacters[WantId].m_Active)
			{
				m_RtPfTargetPoint = pGame->m_aClients[WantId].m_Predicted.m_Pos;
				m_RtPfTargetValid = true;
			}
		}
		m_RtPfAStar.Run.RootCore = m_RtPfRebuildCore;
		m_RtPfAStar.Run.RootFreeze = m_RtPfRebuildFreeze;
		m_RtPfAStar.Run.RootJumpedTotal = m_RtPfRebuildCore.JumpedTotal;
		m_RtPfAStar.Run.TargetPoint = m_RtPfTargetPoint;
		m_RtPfAStar.Run.TargetValid = Mode != 0 && m_RtPfTargetValid;
		m_RtPfAStar.Run.GoalRadius = Mode == 1 ? 16.0f :
			((Mode == 2 || Mode == 3) ? (float)g_Config.m_KxRtPfStandRadius : 0.0f);
		m_RtPfAnchorTick = Client()->PredGameTick(g_Config.m_ClDummy);
		m_RtPfAStar.Run.SimStartTick = m_RtPfAnchorTick;
		m_RtPfAnchorPosted = true;
		m_RtPfSearchDone.store(false, std::memory_order_relaxed);
		m_RtPfRebuildPending.store(true);
		m_RtPfPlayIdx = 0;
	}
	m_RtPfPassedPath.clear();
	m_RtPfPassedHookSegs.clear();
	m_RtPfPrevHookState = 0;
	m_RtPfLastProcessedTick = -1;
	m_RtPfLastInputTick = -1;
	m_RtPfReady = false;

	// start the worker
	m_RtPfThreadCancel.store(false);
	m_RtPfThreadRunning.store(true);
	m_RtPfThread = std::thread(&CBotNet::RtPfThreadWorker, this);
	m_RtPfState = 1;

	const char *pRtFlowStatus = "unavailable";
	if(m_RtPfFlowField)
	{
		int sTX = pf_clamp((int)(pChar->GetCore().m_Pos.x / 32.0f), 0, m_MapWidth - 1);
		int sTY = pf_clamp((int)(pChar->GetCore().m_Pos.y / 32.0f), 0, m_MapHeight - 1);
		pRtFlowStatus = (m_RtPfFlowField[sTY * m_MapWidth + sTX] < 1e17f) ? "reachable" : "grid-unreachable (air-distance fallback)";
	}
	dbg_msg("rtpathfinder", "RtPfResetRun: start=(%.0f,%.0f) finishes=%d flow=%s future=%s(%d)",
		pChar->GetCore().m_Pos.x, pChar->GetCore().m_Pos.y,
		(int)RtPfActiveFinishTiles().size(), pRtFlowStatus, g_Config.m_KxRtPfFutureLimit ? "limited" : "unlimited", pf_clamp(g_Config.m_KxRtPfFutureTicks, 1, 300));
}

// Stop: kill the worker and clear all RT state (no FINISHED state — back to IDLE).
void CBotNet::RtPfStop()
{
	RtPfThreadStop();
	PfNodeStoreReset(m_RtPfAStar.Search);
	m_RtPfAStar.SimWorld.reset();
	m_RtPfAStar.BaseWorld.reset();
	m_RtPfAStar.Run.GoalIdx = -1;
	if(m_RtPfBaseWorld)
	{
		delete m_RtPfBaseWorld;
		m_RtPfBaseWorld = nullptr;
	}
	m_RtPfLocalID = -1;
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		m_RtPfInputs.clear();
		m_RtPfPath.clear();
		m_RtPfHookSegs.clear();
		m_RtPfOutInputs.clear();
		m_RtPfOutPath.clear();
		m_RtPfOutSegs.clear();
		m_RtPfPlayIdx = 0;
		m_RtPfAnchorPosted = false;
		m_RtPfSearchDone.store(false, std::memory_order_relaxed);
		m_RtPfRebuildPending.store(false);
		m_RtPfOutValid = false;
		m_RtPfOutTruncateTo = -1;
		m_RtPfPreviewPath.clear();
	}
	m_RtPfPassedPath.clear();
	m_RtPfPassedHookSegs.clear();
	m_RtPfReady = false;
	m_RtPfState = 0;
	m_RtPfAStar.Run.pSimWorld = nullptr;
	m_RtPfAStar.Run.pBaseWorld = nullptr;
	m_RtPfAStar.Run.pPreviewPath = nullptr;
	m_RtPfAStar.Run.pPreviewMutex = nullptr;
	m_RtPfAStar.Run.LivePrefix = false;
	m_RtPfAStar.Run.pOwner = nullptr;
	m_RtPfAStar.Run.pFlowField = nullptr;
	m_RtPfAStar.Run.pForbiddenGrid = nullptr;
	m_RtPfAStar.Run.pCustomFinishGrid = nullptr;
	m_RtPfAStar.Run.pGoalTiles = nullptr;
}

// The worker has already reserved buffer space for these playable inputs.
void CBotNet::RtPfCommitSearchOutput()
{
	if(!m_RtPfOutValid || m_RtPfRebuildPending.load(std::memory_order_relaxed))
		return;
	// The verified plan replaces the unplayed tail the live prefix left
	// behind: shrink back to the requested tick (never below played ones)
	// before appending.
	if(m_RtPfOutTruncateTo >= 0)
	{
		// The tee advanced past the verified plan's first tick while the
		// worker was publishing: the branches cannot be aligned any more.
		// Drop this plan and let the run re-anchor at the live tee.
		if(m_RtPfPlayIdx > m_RtPfOutTruncateTo)
		{
			m_RtPfOutInputs.clear();
			m_RtPfOutPath.clear();
			m_RtPfOutSegs.clear();
			m_RtPfOutValid = false;
			m_RtPfOutTruncateTo = -1;
			return;
		}
		const int Keep = pf_clamp(m_RtPfOutTruncateTo, m_RtPfPlayIdx, (int)m_RtPfInputs.size());
		m_RtPfOutTruncateTo = -1;
		if(Keep < (int)m_RtPfInputs.size())
		{
			m_RtPfInputs.resize(Keep);
			if((int)m_RtPfPath.size() > Keep + 1)
				m_RtPfPath.resize(Keep + 1);
			for(int i = (int)m_RtPfHookSegs.size() - 1; i >= 0; i--)
				if(m_RtPfHookSegs[i].tick >= Keep)
					m_RtPfHookSegs.erase(m_RtPfHookSegs.begin() + i);
		}
	}
	const int Begin = (int)m_RtPfInputs.size();
	m_RtPfInputs.insert(m_RtPfInputs.end(), m_RtPfOutInputs.begin(), m_RtPfOutInputs.end());
	m_RtPfPath.insert(m_RtPfPath.end(), m_RtPfOutPath.begin(), m_RtPfOutPath.end());
	for(const RtPfHookSeg &Seg : m_RtPfOutSegs)
		m_RtPfHookSegs.push_back({Seg.teePos, Seg.hookPos, Begin + Seg.tick});
	m_RtPfOutInputs.clear();
	m_RtPfOutPath.clear();
	m_RtPfOutSegs.clear();
	m_RtPfOutValid = false;
}

bool CBotNet::RtPfMatchesAnchor(CCharacter &Character) const
{
	return RtPfMatchesState(Character, m_RtPfRebuildCore, m_RtPfRebuildFreeze);
}

bool CBotNet::RtPfMatchesState(CCharacter &Character, const PfAState &Anchor, int Freeze)
{
	const CCharacterCore &Core = Character.GetCore();
	return distance(Core.m_Pos, Anchor.Pos) <= 1.0f &&
		distance(Core.m_Vel, Anchor.Vel) <= 0.5f &&
		Core.m_HookState == Anchor.HookState &&
		((Core.m_HookState != HOOK_GRABBED && Core.m_HookState != HOOK_FLYING) ||
			(distance(Core.m_HookPos, Anchor.HookPos) <= 1.0f &&
				distance(Core.m_HookDir, Anchor.HookDir) <= 0.01f &&
				Core.m_HookTick == Anchor.HookTick)) &&
		Core.m_Jumped == Anchor.Jumped &&
		Core.m_JumpedTotal == Anchor.JumpedTotal &&
		Character.m_FreezeTime == Freeze;
}

// Per-tick MAIN-THREAD update — the only place any shared RT variable is
// written (the worker only generates path data): commit the chunk the worker
// produced, record the reproduced history, run the Reconstruct deviation
// check. Runs once per PREDICTED tick — the same
// clock SendInput fires on (the snapshot-driven GameTick advances only when
// a snapshot is applied and skips every second predicted tick).
void CBotNet::UpdateRtPathfinder()
{
	if(m_RtPfState != 1)
		return;
	// The worker owns its map data. OnMapLoad stops it; an unrelated
	// invalidation of the shared grid must not reload it every frame.
	if(!m_RtPfThreadRunning.load())
	{
		RtPfStop();
		return;
	}
	CGameClient *pGame = GameClient();
	if(!pGame || !pGame->m_Snap.m_pLocalInfo)
	{
		RtPfStop();
		return;
	}

	// commit the ticks the worker generated — the only place the plan grows;
	// runs every frame so the worker never stalls on the mailbox
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		if(m_RtPfAStar.Run.Algorithm <= 3)
			RtPfCommitSearchOutput();
		else if(m_RtPfOutValid)
		{
			m_RtPfOutValid = false;
			// worker backtracked: shrink the plan back to the rollback point and
			// drop the hook segments of the retracted ticks
			if(m_RtPfOutTruncateTo >= 0)
			{
				const int Keep = m_RtPfOutTruncateTo;
				m_RtPfOutTruncateTo = -1;
				if(Keep > 0 && Keep < (int)m_RtPfInputs.size())
				{
					m_RtPfInputs.resize(Keep);
					m_RtPfPath.resize(Keep + 1);
					for(int i = (int)m_RtPfHookSegs.size() - 1; i >= 0; i--)
					{
						if(m_RtPfHookSegs[i].tick >= Keep)
							m_RtPfHookSegs.erase(m_RtPfHookSegs.begin() + i);
					}
				}
			}
			const int Base = (int)m_RtPfInputs.size();
			m_RtPfInputs.insert(m_RtPfInputs.end(), m_RtPfOutInputs.begin(), m_RtPfOutInputs.end());
			m_RtPfPath.insert(m_RtPfPath.end(), m_RtPfOutPath.begin(), m_RtPfOutPath.end());
			for(const RtPfHookSeg &s : m_RtPfOutSegs)
				m_RtPfHookSegs.push_back({s.teePos, s.hookPos, Base + s.tick});
			m_RtPfOutInputs.clear();
			m_RtPfOutPath.clear();
			m_RtPfOutSegs.clear();
		}
	}

	// per-tick gate (predicted tick)
	const int Tick = Client()->PredGameTick(g_Config.m_ClDummy);
	if(Tick == m_RtPfLastProcessedTick)
		return;
	m_RtPfLastProcessedTick = Tick;

	const int LocalID = pGame->m_Snap.m_LocalClientId;
	const int BufferLimit = g_Config.m_KxRtPfFutureLimit ? pf_clamp(g_Config.m_KxRtPfFutureTicks, 1, 300) : 0;
	if(LocalID != m_RtPfLocalID || m_RtPfRunMode != g_Config.m_KxRtPfMode ||
		m_RtPfBufferLimit != BufferLimit ||
		((m_RtPfRunMode == 2 || m_RtPfRunMode == 3) && m_RtPfAStar.Run.GoalRadius != (float)g_Config.m_KxRtPfStandRadius))
	{
		RtPfResetRun();
		return;
	}
	CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(LocalID);
	if(!pChar)
	{
		RtPfStop();
		return;
	}
	const CCharacterCore &Core = pChar->GetCore();
	bool FreeCamTargetChanged = false;
	bool PointTargetChanged = false;
	const int TargetMode = m_RtPfRunMode;
	vec2 CurrentTarget = Core.m_Pos;
	bool TargetValid = TargetMode == 0;
	if(TargetMode == 1)
	{
		CurrentTarget = pGame->m_Controls.m_aTargetPos[g_Config.m_ClDummy];
		TargetValid = true;
	}
	else if(TargetMode == 3)
	{
		CurrentTarget = pGame->m_Camera.m_Center;
		const int64_t Now = time_get();
		if(Now - m_RtPfFreeCamLastCheck >= time_freq() / 10)
		{
			m_RtPfFreeCamLastCheck = Now;
			std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
			if(distance(CurrentTarget, m_RtPfTargetPoint) >= 64.0f)
			{
				m_RtPfTargetPoint = CurrentTarget;
				FreeCamTargetChanged = true;
			}
		}
		TargetValid = true;
	}
	else if(TargetMode == 2)
	{
		const int WantId = g_Config.m_KxRtPfTargetId;
		if(WantId >= 0 && WantId < MAX_CLIENTS && WantId != pGame->m_Snap.m_LocalClientId &&
			pGame->m_Snap.m_aCharacters[WantId].m_Active)
		{
			CurrentTarget = pGame->m_aClients[WantId].m_Predicted.m_Pos;
			TargetValid = true;
		}
	}
	if(TargetMode != 3)
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		const float ReplanDistance = TargetMode == 2 ?
			std::max(32.0f, (float)g_Config.m_KxRtPfStandRadius * 0.5f) : 32.0f;
		PointTargetChanged = TargetMode != 0 && (m_RtPfTargetValid != TargetValid ||
			(TargetValid && distance(CurrentTarget, m_RtPfTargetPoint) >= ReplanDistance));
		if(PointTargetChanged)
			m_RtPfTargetPoint = CurrentTarget;
		m_RtPfTargetValid = TargetValid;
	}
	if(TargetMode == 3)
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		m_RtPfTargetValid = TargetValid;
	}

	// ── Finish: the live tee reached a finish tile — the run is complete.
	if(TargetMode == 0 && RtPfIsAtFinishPos(Core.m_Pos))
	{
		dbg_msg("rtpathfinder", "finish reached — run complete");
		RtPfStop();
		return;
	}

	// ── Keep one search alive per root while braking. Reposting the root every
	// predicted tick would continually reset A*/Beam before it can finish.
	// If a completed plan's root no longer matches the live state, the block
	// below posts one fresh root; otherwise playback can start from that plan.
	if(!m_RtPfReady)
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		const bool TargetChanged = FreeCamTargetChanged || PointTargetChanged;
		const bool SearchDone = m_RtPfSearchDone.load(std::memory_order_relaxed);
		const bool SettledSinceAnchor = m_RtPfAnchorPosted && Core.m_HookState == HOOK_IDLE &&
			length(Core.m_Vel) <= 0.125f && pChar->m_FreezeTime == 0 &&
			(m_RtPfRebuildCore.HookState != HOOK_IDLE || length(m_RtPfRebuildCore.Vel) > 0.5f || m_RtPfRebuildFreeze > 0);
		if(m_RtPfAnchorPosted && (!m_RtPfInputs.empty() || TargetChanged || SearchDone || SettledSinceAnchor))
		{
			if(!TargetChanged && RtPfMatchesAnchor(*pChar))
				return;
			m_RtPfAnchorPosted = false;
		}
		if(m_RtPfAnchorPosted)
			return;
		m_RtPfInputs.clear();
		m_RtPfPath.clear();
		m_RtPfHookSegs.clear();
		m_RtPfOutInputs.clear();
		m_RtPfOutPath.clear();
		m_RtPfOutSegs.clear();
		m_RtPfOutValid = false;
		m_RtPfOutTruncateTo = -1;
		m_RtPfPreviewPath.clear();
		m_RtPfPath.push_back(Core.m_Pos);
		m_RtPfPlayIdx = 0;
		m_RtPfLastInputTick = -1;
		m_RtPfRebuildCore.Pos = Core.m_Pos;
		m_RtPfRebuildCore.Vel = Core.m_Vel;
		m_RtPfRebuildCore.HookState = Core.m_HookState;
		m_RtPfRebuildCore.HookPos = Core.m_HookPos;
		m_RtPfRebuildCore.HookDir = Core.m_HookDir;
		m_RtPfRebuildCore.HookTick = Core.m_HookTick;
		m_RtPfRebuildCore.Jumped = Core.m_Jumped;
		m_RtPfRebuildCore.JumpedTotal = Core.m_JumpedTotal;
		m_RtPfRebuildFreeze = pChar->m_FreezeTime;
		m_RtPfAnchorTick = Tick;
		m_RtPfAnchorPosted = true;
		m_RtPfSearchDone.store(false, std::memory_order_relaxed);
		m_RtPfRebuildPending.store(true);
		return;
	}

	// history — the already reproduced path (Show Previous Path)
	if(m_RtPfPassedPath.empty() || distance(m_RtPfPassedPath.back(), Core.m_Pos) > 0.001f)
		m_RtPfPassedPath.push_back(Core.m_Pos);
	if(Core.m_HookState == HOOK_GRABBED && m_RtPfPrevHookState != HOOK_GRABBED)
		m_RtPfPassedHookSegs.push_back({Core.m_Pos, Core.m_HookPos, Tick});
	m_RtPfPrevHookState = Core.m_HookState;

	// Reconstruct: planned position after this tick vs the real one — clear
	// the plan and post the live state as the new root; the worker refills it
	// and the input hook resumes playback in sync (anchor-freshness check).
	if((FreeCamTargetChanged || PointTargetChanged || (m_RtPfLastInputTick == Tick && g_Config.m_KxRtPfReconstruct &&
		m_RtPfLastInputIdx + 1 < (int)m_RtPfPath.size() &&
		distance(Core.m_Pos, m_RtPfPath[m_RtPfLastInputIdx + 1]) >= (float)g_Config.m_KxRtPfTrigger)))
	{
		if(FreeCamTargetChanged || PointTargetChanged)
			dbg_msg("rtpathfinder", "point target moved — rebuilding the future path");
		else
			dbg_msg("rtpathfinder", "reconstruct: deviation >= %d — re-anchoring from the live position", g_Config.m_KxRtPfTrigger);
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
			m_RtPfInputs.clear();
			m_RtPfPath.clear();
			m_RtPfHookSegs.clear();
			m_RtPfOutInputs.clear();
			m_RtPfOutPath.clear();
			m_RtPfOutSegs.clear();
			m_RtPfPath.push_back(Core.m_Pos);
			m_RtPfPlayIdx = 0;
			m_RtPfLastInputTick = -1;
			m_RtPfOutValid = false;
			m_RtPfOutTruncateTo = -1;
			m_RtPfPreviewPath.clear();
			m_RtPfReady = false; // brake + re-anchor; the hook resumes on a fresh plan
			m_RtPfAnchorPosted = true;
			m_RtPfSearchDone.store(false, std::memory_order_relaxed);
			m_RtPfAnchorTick = Tick;
			m_RtPfRebuildCore.Pos = Core.m_Pos;
			m_RtPfRebuildCore.Vel = Core.m_Vel;
			m_RtPfRebuildCore.HookState = Core.m_HookState;
			m_RtPfRebuildCore.HookPos = Core.m_HookPos;
			m_RtPfRebuildCore.HookDir = Core.m_HookDir;
			m_RtPfRebuildCore.HookTick = Core.m_HookTick;
			m_RtPfRebuildCore.Jumped = Core.m_Jumped;
			m_RtPfRebuildCore.JumpedTotal = Core.m_JumpedTotal;
			m_RtPfRebuildFreeze = pChar->m_FreezeTime;
			m_RtPfRebuildPending.store(true);
		return; // cursor stays at 0 — the fresh plan starts at the live position
	}
}

// Apply the current plan input. While searching, release the movement keys
// and resume only if prediction still matches the root of the solved route.
bool CBotNet::ApplyRtPfRealInput(CNetObj_PlayerInput *pInput)
{
	if(m_RtPfState != 1 || !pInput)
		return false;
	CGameClient *pGame = GameClient();
	if(pGame->m_Tas.IsRealPlaying() || pGame->m_Snap.m_LocalClientId != m_RtPfLocalID)
		return false; // TAS real replay owns the input

	const int Tick = Client()->PredGameTick(g_Config.m_ClDummy);
	std::lock_guard<std::mutex> lock(m_RtPfDataMutex);

	// pull freshly generated ticks straight from the worker mailbox — the
	// UpdateRtPathfinder commit may not have run since the worker published
	// and the resume must not wait for it
	if(m_RtPfAStar.Run.Algorithm <= 3)
		RtPfCommitSearchOutput();
	else if(m_RtPfPlayIdx >= (int)m_RtPfInputs.size() && m_RtPfOutTruncateTo < 0 &&
		!m_RtPfOutInputs.empty() && !m_RtPfRebuildPending.load(std::memory_order_relaxed))
	{
		const int Base = (int)m_RtPfInputs.size();
		m_RtPfInputs.insert(m_RtPfInputs.end(), m_RtPfOutInputs.begin(), m_RtPfOutInputs.end());
		m_RtPfPath.insert(m_RtPfPath.end(), m_RtPfOutPath.begin(), m_RtPfOutPath.end());
		for(const RtPfHookSeg &s : m_RtPfOutSegs)
			m_RtPfHookSegs.push_back({s.teePos, s.hookPos, Base + s.tick});
		m_RtPfOutInputs.clear();
		m_RtPfOutPath.clear();
		m_RtPfOutSegs.clear();
		m_RtPfOutValid = false;
	}

	int InputIdx = -1;
	if(m_RtPfReady)
	{
		InputIdx = Tick == m_RtPfLastInputTick ? m_RtPfLastInputIdx : m_RtPfPlayIdx;
		if(InputIdx < 0 || InputIdx >= (int)m_RtPfInputs.size())
		{
			InputIdx = -1;
			// The search is still filling the plan: hold the last planned
			// input so the tee keeps moving instead of stopping and losing
			// the whole plan. Once the search is done the plan is truly
			// exhausted and the run re-anchors at the live tee.
			if(!m_RtPfSearchDone.load(std::memory_order_relaxed) && !m_RtPfInputs.empty())
			{
				const CNetObj_PlayerInput *pLast = &m_RtPfInputs.back();
				pInput->m_Direction = pLast->m_Direction;
				pInput->m_Jump = pLast->m_Jump;
				pInput->m_Hook = pLast->m_Hook;
				pInput->m_Fire = 0;
				pInput->m_TargetX = pLast->m_TargetX;
				pInput->m_TargetY = pLast->m_TargetY;
				return true;
			}
			// Keep an in-flight refill if a neutral tick won't move its
			// root. Otherwise the next update must anchor at the live tee.
			CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(m_RtPfLocalID);
			const bool CanWait = pChar && !m_RtPfSearchDone.load(std::memory_order_relaxed) &&
				pChar->GetCore().m_HookState == HOOK_IDLE && length(pChar->GetCore().m_Vel) <= 0.125f &&
				pChar->m_FreezeTime == 0;
			if(!CanWait)
			{
				m_RtPfReady = false;
				m_RtPfAnchorPosted = false;
			}
		}
	}
	else if(m_RtPfPlayIdx == 0 && (int)m_RtPfInputs.size() > 0 &&
		!m_RtPfRebuildPending.load(std::memory_order_relaxed))
	{
		CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(m_RtPfLocalID);
		if(pChar && RtPfMatchesAnchor(*pChar))
		{
			// A completed search can outlive one predicted tick. If braking
			// kept the root state unchanged, its first planned input is still
			// valid; otherwise UpdateRtPathfinder posts a fresh root.
			m_RtPfReady = true;
			m_RtPfAnchorPosted = false;
			InputIdx = 0;
		}
	}

	if(InputIdx >= 0)
	{
		const CNetObj_PlayerInput *pSrc = &m_RtPfInputs[InputIdx];
		if(Tick != m_RtPfLastInputTick)
		{
			m_RtPfPlayIdx = InputIdx + 1;
		}
		m_RtPfLastInputTick = Tick;
		m_RtPfLastInputIdx = InputIdx;
		pInput->m_Direction = pSrc->m_Direction;
		pInput->m_Jump = pSrc->m_Jump;
		pInput->m_Hook = pSrc->m_Hook;
		pInput->m_Fire = 0; // plans never fire — the player's fire key must not leak in
		pInput->m_TargetX = pSrc->m_TargetX;
		pInput->m_TargetY = pSrc->m_TargetY;
		return true;
	}

	// braking while the worker (re)anchors — deterministic standstill
	pInput->m_Direction = 0;
	pInput->m_Jump = 0;
	pInput->m_Hook = 0;
	pInput->m_Fire = 0;
	pInput->m_TargetX = 0;
	pInput->m_TargetY = -1; // aim up, avoid the (0,0) target
	return true;
}

bool CBotNet::RtPfFakeAimOffset(vec2 *pOffset)
{
	if(!pOffset || m_RtPfState != 1 || !m_RtPfReady)
		return false;
	std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
	const int Idx = m_RtPfLastInputIdx;
	if(m_RtPfLastInputTick != Client()->PredGameTick(g_Config.m_ClDummy))
		return false;
	if(Idx < 0 || Idx >= (int)m_RtPfInputs.size())
		return false;

	const int Speed = pf_clamp(g_Config.m_KxFakeAimSpeed, 1, 100);
	constexpr float AimDistance = 200.0f;
	const CNetObj_PlayerInput &Current = m_RtPfInputs[Idx];
	vec2 Offset((float)Current.m_TargetX, (float)Current.m_TargetY);
	const int Mode = pf_clamp(g_Config.m_KxRtPfFakeAimMode, 0, 5);
	if(Mode == 1 || Mode == 3)
	{
		auto IsAnchor = [](const CNetObj_PlayerInput &Input, const CNetObj_PlayerInput &Previous) {
			return Input.m_Fire != Previous.m_Fire || (Input.m_Hook && !Previous.m_Hook);
		};
		int Anchor = 0;
		for(int i = 1; i <= Idx; ++i)
			if(IsAnchor(m_RtPfInputs[i], m_RtPfInputs[i - 1]))
				Anchor = i;
		const CNetObj_PlayerInput &From = m_RtPfInputs[Anchor];
		const vec2 P0((float)From.m_TargetX, (float)From.m_TargetY);
		if(Mode == 3)
			Offset = P0;
		else
		{
			int Next = -1;
			for(int i = Idx + 1; i < (int)m_RtPfInputs.size(); ++i)
				if(IsAnchor(m_RtPfInputs[i], m_RtPfInputs[i - 1]))
				{
					Next = i;
					break;
				}
			if(Next < 0)
				Offset = P0;
			else
			{
				const CNetObj_PlayerInput &To = m_RtPfInputs[Next];
				const vec2 P1((float)To.m_TargetX, (float)To.m_TargetY);
				const float Alpha = (float)(Idx - Anchor) / (float)(Next - Anchor);
				const float A0 = atan2f(P0.y, P0.x);
				const float A1 = atan2f(P1.y, P1.x);
				const float Delta = atan2f(sinf(A1 - A0), cosf(A1 - A0));
				const float Len = mix(length(P0), length(P1), Alpha);
				Offset = vec2(cosf(A0 + Delta * Alpha), sinf(A0 + Delta * Alpha)) * Len;
			}
		}
	}
	else if(Mode == 2)
	{
		float Hash = sinf((float)(Idx / Speed) * 12.9898f) * 43758.5473f;
		Hash -= floorf(Hash);
		const float Angle = Hash * 2.0f * pi;
		Offset = vec2(cosf(Angle), sinf(Angle)) * AimDistance;
	}
	else if(Mode == 4)
	{
		const float Angle = (float)Idx * (Speed / 100.0f) * 0.5f;
		Offset = vec2(cosf(Angle), sinf(Angle)) * AimDistance;
	}
	else if(Mode == 5)
	{
		const int LagIdx = (Idx / Speed) * Speed;
		const CNetObj_PlayerInput &Lagged = m_RtPfInputs[LagIdx];
		Offset = vec2((float)Lagged.m_TargetX, (float)Lagged.m_TargetY);
	}
	*pOffset = Offset;
	return true;
}

// RT flow field: multi-source FMM to the RT finish tiles (own storage,
// separate from the Pathfinder tab's m_PfFlowField). Honors the RT editor's
// forbidden zones and the shared Freedom Path / Freeze Support settings.
void CBotNet::RtPfComputeFlowField()
{
	if(!m_MapGridLoaded || m_MapWidth <= 0 || m_MapHeight <= 0)
		return;

	const int Size = m_MapWidth * m_MapHeight;
	if(!m_RtPfFlowField)
		m_RtPfFlowField = new float[Size];

	// (re)collect the natural finish tile centers
	m_RtPfFinishTiles.clear();
	for(int ty = 0; ty < m_MapHeight; ty++)
	{
		for(int tx = 0; tx < m_MapWidth; tx++)
		{
			const int idx = ty * m_MapWidth + tx;
			if(m_pMapGrid[idx] == TILE_FINISH || m_pFrontGrid[idx] == TILE_FINISH)
				m_RtPfFinishTiles.push_back(vec2(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f));
		}
	}

	const std::vector<vec2> &vSources = RtPfActiveFinishTiles();
	if(vSources.empty())
	{
		for(int i = 0; i < Size; i++)
			m_RtPfFlowField[i] = 1e18f;
		return;
	}

	auto fnTileWalk = [this](int tx, int ty) -> bool {
		if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
			return false;
		if(m_pRtForbiddenGrid && m_pRtForbiddenGrid[ty * m_MapWidth + tx])
			return false;
		const int Idx = ty * m_MapWidth + tx;
		const unsigned char Tile = m_pMapGrid[Idx];
		const unsigned char Front = m_pFrontGrid[Idx];
		return Tile != TILE_SOLID && Tile != TILE_DEATH && Tile != TILE_NOHOOK &&
			Front != TILE_SOLID && Front != TILE_DEATH;
	};
	auto fnTileFreeze = [this](int tx, int ty) -> bool {
		if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
			return false;
		const int idx = ty * m_MapWidth + tx;
		return m_pMapGrid[idx] == TILE_FREEZE || m_pMapGrid[idx] == TILE_DFREEZE ||
		       m_pFrontGrid[idx] == TILE_FREEZE || m_pFrontGrid[idx] == TILE_DFREEZE;
	};

	std::vector<std::pair<int, int>> vSrcTiles;
	for(const vec2 &fp : vSources)
	{
		const int tx = (int)(fp.x / 32.0f);
		const int ty = (int)(fp.y / 32.0f);
		if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
			continue;
		vSrcTiles.emplace_back(tx, ty);
	}

	// RT Freedom Path: tiles far from any non-air tile are cheaper, so the
	// plan prefers open space. Uses the RT editor's independent forbidden grid.
	const float freedomRatio = (g_Config.m_KxRtPfFreedom != 0) ? (float)g_Config.m_KxRtPfFreedomRatio / 10.0f : 0.0f;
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
				const int idx = ty * m_MapWidth + tx;
				if(m_pMapGrid[idx] != TILE_AIR || m_pFrontGrid[idx] != TILE_AIR ||
					(m_pRtForbiddenGrid && m_pRtForbiddenGrid[idx]))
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
			const int x = vBfs[qi].first, y = vBfs[qi].second;
			const int d = vClear[y * m_MapWidth + x];
			for(int k = 0; k < 4; k++)
			{
				const int nx = x + s_hopDc[k], ny = y + s_hopDr[k];
				if(nx < 0 || ny < 0 || nx >= m_MapWidth || ny >= m_MapHeight)
					continue;
				const int nIdx = ny * m_MapWidth + nx;
				if(vClear[nIdx] >= 0)
					continue;
				vClear[nIdx] = d + 1;
				vBfs.push_back(std::make_pair(nx, ny));
			}
		}
		vHop.resize(Size);
		for(int i = 0; i < Size; i++)
		{
			const float speed = 1.0f + freedomRatio * (float)vClear[i];
			vHop[i] = 1.0f / (speed * speed);
		}
	}
	const float *pHop = vHop.empty() ? nullptr : vHop.data();

	// Phase 1: freeze impassable
	PfBfsFill(m_RtPfFlowField, m_MapWidth, m_MapHeight, vSrcTiles, fnTileWalk, fnTileFreeze, false, pHop);

	// Phase 2 (RT Freeze Support setting): only if phase 1 cannot reach
	// the live position — the only route crosses freeze.
	if(g_Config.m_KxRtPfFreezeSupport != 0)
	{
		CGameClient *pGame = GameClient();
		if(pGame && pGame->m_Snap.m_pLocalInfo)
		{
			CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(pGame->m_Snap.m_LocalClientId);
			if(pChar)
			{
				const vec2 pos = pChar->GetCore().m_Pos;
				const int sTX = pf_clamp((int)(pos.x / 32.0f), 0, m_MapWidth - 1);
				const int sTY = pf_clamp((int)(pos.y / 32.0f), 0, m_MapHeight - 1);
				if(m_RtPfFlowField[sTY * m_MapWidth + sTX] >= 1e17f)
					PfBfsFill(m_RtPfFlowField, m_MapWidth, m_MapHeight, vSrcTiles, fnTileWalk, fnTileFreeze, true, pHop);
			}
		}
	}
}

// =========================================================
// RT TILE EDITOR — separate forbidden zones + custom finish
// (RT Pathfinder and Pathfinder editors share NOTHING: mode,
// tile lists and collision grids are all RT-owned.)
// =========================================================

bool CBotNet::RtPfTileCanBeCustomFinish(int tx, int ty)
{
	// Same tile rules as the Pathfinder editor (map-only check).
	return PfTileCanBeCustomFinish(tx, ty);
}

void CBotNet::RtPfAddForbiddenTile(int tx, int ty)
{
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight || !m_pRtForbiddenGrid)
		return;
	const int idx = ty * m_MapWidth + tx;
	if(m_pRtForbiddenGrid[idx])
		return;
	if(m_pRtCustomFinishGrid && m_pRtCustomFinishGrid[idx])
	{
		// mutual exclusion with the RT custom finish (inlined: no double re-anchor)
		m_pRtCustomFinishGrid[idx] = 0;
		vec2 c(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f);
		for(size_t i = 0; i < m_RtPfCustomFinishTiles.size(); i++)
		{
			if(m_RtPfCustomFinishTiles[i].x == c.x && m_RtPfCustomFinishTiles[i].y == c.y)
			{
				m_RtPfCustomFinishTiles.erase(m_RtPfCustomFinishTiles.begin() + i);
				break;
			}
		}
	}
	m_pRtForbiddenGrid[idx] = 1;
	m_RtPfForbiddenTiles.push_back(vec2(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f));
	RtPfAfterEditorChange();
}

void CBotNet::RtPfRemoveForbiddenTile(int tx, int ty)
{
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight || !m_pRtForbiddenGrid)
		return;
	const int idx = ty * m_MapWidth + tx;
	if(!m_pRtForbiddenGrid[idx])
		return;
	m_pRtForbiddenGrid[idx] = 0;
	vec2 c(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f);
	for(size_t i = 0; i < m_RtPfForbiddenTiles.size(); i++)
	{
		if(m_RtPfForbiddenTiles[i].x == c.x && m_RtPfForbiddenTiles[i].y == c.y)
		{
			m_RtPfForbiddenTiles.erase(m_RtPfForbiddenTiles.begin() + i);
			break;
		}
	}
	RtPfAfterEditorChange();
}

void CBotNet::RtPfAddCustomFinishTile(int tx, int ty)
{
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight || !m_pRtCustomFinishGrid)
		return;
	const int idx = ty * m_MapWidth + tx;
	if(m_pRtCustomFinishGrid[idx])
		return;
	if(m_pRtForbiddenGrid && m_pRtForbiddenGrid[idx])
	{
		// mutual exclusion with the RT forbidden zone (inlined: no double re-anchor)
		m_pRtForbiddenGrid[idx] = 0;
		vec2 c(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f);
		for(size_t i = 0; i < m_RtPfForbiddenTiles.size(); i++)
		{
			if(m_RtPfForbiddenTiles[i].x == c.x && m_RtPfForbiddenTiles[i].y == c.y)
			{
				m_RtPfForbiddenTiles.erase(m_RtPfForbiddenTiles.begin() + i);
				break;
			}
		}
	}
	m_pRtCustomFinishGrid[idx] = 1;
	m_RtPfCustomFinishTiles.push_back(vec2(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f));
	RtPfAfterEditorChange();
}

void CBotNet::RtPfRemoveCustomFinishTile(int tx, int ty)
{
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight || !m_pRtCustomFinishGrid)
		return;
	const int idx = ty * m_MapWidth + tx;
	if(!m_pRtCustomFinishGrid[idx])
		return;
	m_pRtCustomFinishGrid[idx] = 0;
	vec2 c(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f);
	for(size_t i = 0; i < m_RtPfCustomFinishTiles.size(); i++)
	{
		if(m_RtPfCustomFinishTiles[i].x == c.x && m_RtPfCustomFinishTiles[i].y == c.y)
		{
			m_RtPfCustomFinishTiles.erase(m_RtPfCustomFinishTiles.begin() + i);
			break;
		}
	}
	RtPfAfterEditorChange();
}

void CBotNet::RtPfClearForbiddenTiles()
{
	if(m_RtPfForbiddenTiles.empty() || !m_pRtForbiddenGrid)
		return;
	mem_zero(m_pRtForbiddenGrid, (size_t)m_MapWidth * m_MapHeight);
	m_RtPfForbiddenTiles.clear();
	RtPfAfterEditorChange();
}

void CBotNet::RtPfClearCustomFinishTiles()
{
	if(m_RtPfCustomFinishTiles.empty() || !m_pRtCustomFinishGrid)
		return;
	mem_zero(m_pRtCustomFinishGrid, (size_t)m_MapWidth * m_MapHeight);
	m_RtPfCustomFinishTiles.clear();
	RtPfAfterEditorChange();
}

// RT editor input loop — mirrors UpdatePfTileEditor, RT-owned state.
void CBotNet::UpdateRtPfTileEditor()
{
	if(m_RtPfEditorMode == 0)
	{
		m_RtPfEditCleaned = false;
		return;
	}
	CGameClient *pGame = GameClient();
	if(pGame && !m_RtPfEditCleaned)
	{
		CNetObj_PlayerInput &In = pGame->m_Controls.m_aInputData[g_Config.m_ClDummy];
		In.m_Fire &= ~1;
		In.m_Hook = 0;
		m_RtPfEditCleaned = true;
	}
	if(g_Config.m_ClClickGui != 0)
		return;
	if(!pGame || pGame->m_Menus.IsActive())
		return;
	bool lmb = Input()->KeyIsPressed(KEY_MOUSE_1) || m_RtPfEditFireHeld;
	bool rmb = Input()->KeyIsPressed(KEY_MOUSE_2) || m_RtPfEditHookHeld;
	if(!m_MapGridLoaded)
		LoadMapGrid();
	if(!m_MapGridLoaded || !m_pRtForbiddenGrid || !m_pRtCustomFinishGrid)
		return;
	vec2 cam = pGame->m_Camera.m_Center;
	vec2 aim = cam + (pGame->m_Controls.m_aTargetPos[g_Config.m_ClDummy] - cam) * pGame->m_Camera.m_Zoom;
	int tx = (int)floorf(aim.x / 32.0f);
	int ty = (int)floorf(aim.y / 32.0f);
	if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
		return;
	if(m_RtPfEditorMode == 1)
	{
		if(lmb && !rmb)
			RtPfAddForbiddenTile(tx, ty);
		else if(rmb && !lmb)
			RtPfRemoveForbiddenTile(tx, ty);
	}
	else if(m_RtPfEditorMode == 2)
	{
		if(rmb && !lmb)
			RtPfRemoveCustomFinishTile(tx, ty);
		else if(lmb && !rmb && RtPfTileCanBeCustomFinish(tx, ty))
			RtPfAddCustomFinishTile(tx, ty);
	}
}

void CBotNet::RenderRtPfTileEditor()
{
	if(!m_MapGridLoaded)
		return;
	if(m_RtPfEditorMode == 0 && m_RtPfForbiddenTiles.empty() && m_RtPfCustomFinishTiles.empty())
		return;
	CGameClient *pGame = GameClient();
	if(!pGame)
		return;
	Graphics()->MapScreenToInterface(pGame->m_Camera.m_Center.x, pGame->m_Camera.m_Center.y, pGame->m_Camera.m_Zoom);
	float alpha = KxLineAlpha(KX_LINE_RT_PATHFINDER);
	int lineSize = KxLineSize(KX_LINE_RT_PATHFINDER);
	float halfWidth = 0.5f + (float)(lineSize - 1) * 0.25f;
	vec2 cam = pGame->m_Camera.m_Center;
	float zoom = pGame->m_Camera.m_Zoom;
	float viewHalfW = zoom * (float)Graphics()->ScreenWidth() * 0.5f + 64.0f;
	float viewHalfH = zoom * (float)Graphics()->ScreenHeight() * 0.5f + 64.0f;
	Graphics()->TextureClear();
	Graphics()->QuadsBegin();
	Graphics()->SetColor(0.85f, 0.15f, 0.15f, alpha * 0.5f);
	for(const vec2 &t : m_RtPfForbiddenTiles)
	{
		if(t.x < cam.x - viewHalfW || t.x > cam.x + viewHalfW || t.y < cam.y - viewHalfH || t.y > cam.y + viewHalfH)
			continue;
		IGraphics::CFreeformItem Quad(
			t.x - 16.0f, t.y - 16.0f, t.x + 16.0f, t.y - 16.0f,
			t.x - 16.0f, t.y + 16.0f, t.x + 16.0f, t.y + 16.0f);
		Graphics()->QuadsDrawFreeform(&Quad, 1);
	}
	Graphics()->SetColor(0.20f, 0.85f, 0.30f, alpha * 0.5f);
	for(const vec2 &t : m_RtPfCustomFinishTiles)
	{
		if(t.x < cam.x - viewHalfW || t.x > cam.x + viewHalfW || t.y < cam.y - viewHalfH || t.y > cam.y + viewHalfH)
			continue;
		IGraphics::CFreeformItem Quad(
			t.x - 16.0f, t.y - 16.0f, t.x + 16.0f, t.y - 16.0f,
			t.x - 16.0f, t.y + 16.0f, t.x + 16.0f, t.y + 16.0f);
		Graphics()->QuadsDrawFreeform(&Quad, 1);
	}
	Graphics()->QuadsEnd();
	if(m_RtPfEditorMode != 0)
	{
		vec2 aim = cam + (pGame->m_Controls.m_aTargetPos[g_Config.m_ClDummy] - cam) * zoom;
		int tx = (int)floorf(aim.x / 32.0f);
		int ty = (int)floorf(aim.y / 32.0f);
		if(tx >= 0 && ty >= 0 && tx < m_MapWidth && ty < m_MapHeight &&
			(m_RtPfEditorMode == 1 || RtPfTileCanBeCustomFinish(tx, ty)))
		{
			float x0 = tx * 32.0f;
			float y0 = ty * 32.0f;
			float x1 = x0 + 32.0f;
			float y1 = y0 + 32.0f;
			float r = (m_RtPfEditorMode == 1) ? 0.95f : 0.25f;
			float g = (m_RtPfEditorMode == 1) ? 0.20f : 0.95f;
			float b = (m_RtPfEditorMode == 1) ? 0.20f : 0.35f;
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
// RT PATH RENDERING
// =========================================================
void CBotNet::RenderRtPathfinderPath()
{
	if(m_RtPfState != 1)
		return;
	CGameClient *pGame = GameClient();
	if(!pGame)
		return;

	// snapshot the plan (the worker mutates it concurrently)
	std::vector<vec2> vPath;
	std::vector<RtPfHookSeg> vSegs;
	std::vector<vec2> vPreview;
	int playIdx = 0;
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		vPath = m_RtPfPath;
		vSegs = m_RtPfHookSegs;
		vPreview = m_RtPfPreviewPath;
		playIdx = m_RtPfPlayIdx;
	}
	if(playIdx < 0)
		playIdx = 0;

	// No verified plan yet (the search is still running): draw the worker's
	// live preview — the same "best open node" path the Pathfinder tab shows
	// while its search runs — so progress is visible instead of an empty map.
	bool ShowingPreview = false;
	if(vPath.size() < 2 && vPreview.size() >= 2)
	{
		vPath = std::move(vPreview);
		playIdx = 0;
		ShowingPreview = true;
	}

	Graphics()->MapScreenToInterface(pGame->m_Camera.m_Center.x, pGame->m_Camera.m_Center.y, pGame->m_Camera.m_Zoom);
	Graphics()->TextureClear();

	ColorRGBA BaseColor = ColorRGBA(KxLineColor(KX_LINE_RT_PATHFINDER), true);
	float ConfigAlpha = KxLineAlpha(KX_LINE_RT_PATHFINDER);
	int LineSize = KxLineSize(KX_LINE_RT_PATHFINDER);
	float HalfWidth = 0.5f + (float)(LineSize - 1) * 0.25f;

	// Show Speed affects BOTH Show Path and Show Previous Path.
	auto fnSpeedColor = [](float speed) -> ColorRGBA {
		const float MAX_SPEED = 30.0f;
		float t = std::clamp(speed / MAX_SPEED, 0.0f, 1.0f);
		float hue = t * 300.0f;
		return color_cast<ColorRGBA>(ColorHSLA(hue / 360.0f, 1.0f, 0.5f, true));
	};
	auto fnSegColor = [&](float speed, int segIdx) -> ColorRGBA {
		if(g_Config.m_KxRtPfShowSpeed)
			return fnSpeedColor(speed);
		return ColorRGBA(KxLineColorAt(KX_LINE_RT_PATHFINDER, segIdx), true);
	};

	// ── Show Field — own flow field (same arrows as the Pathfinder tab) ──
	if(g_Config.m_KxRtPfShowField && m_RtPfFlowField && m_MapWidth > 0 && m_MapHeight > 0)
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
				float fd = m_RtPfFlowField[ty * m_MapWidth + tx];
				if(fd >= 1e17f || fd == 0.0f)
					continue;
				float fdx_m = (tx > 0) ? m_RtPfFlowField[ty * m_MapWidth + (tx - 1)] : fd;
				float fdx_p = (tx < m_MapWidth - 1) ? m_RtPfFlowField[ty * m_MapWidth + (tx + 1)] : fd;
				float fdy_m = (ty > 0) ? m_RtPfFlowField[(ty - 1) * m_MapWidth + tx] : fd;
				float fdy_p = (ty < m_MapHeight - 1) ? m_RtPfFlowField[(ty + 1) * m_MapWidth + tx] : fd;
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

	// ── Show Hooks — future planned segs full alpha, reproduced segs half ──
	if(g_Config.m_KxRtPfShowHooks)
	{
		auto fnHookQuad = [&](const RtPfHookSeg &seg, float a) {
			vec2 p0 = seg.teePos;
			vec2 p1 = seg.hookPos;
			vec2 d = p1 - p0;
			float len = length(d);
			if(len < 0.001f)
				return;
			vec2 Dir = d / len;
			vec2 Perp = vec2(Dir.y, -Dir.x) * HalfWidth;
			IGraphics::CFreeformItem Quad(
				p0.x - Perp.x, p0.y - Perp.y,
				p0.x + Perp.x, p0.y + Perp.y,
				p1.x - Perp.x, p1.y - Perp.y,
				p1.x + Perp.x, p1.y + Perp.y);
			Graphics()->SetColor(0.2f, 0.4f, 1.0f, a);
			Graphics()->QuadsDrawFreeform(&Quad, 1);
		};
		auto fnHookLine = [&](const RtPfHookSeg &seg, float a) {
			Graphics()->SetColor(0.2f, 0.4f, 1.0f, a);
			IGraphics::CLineItem Line(seg.teePos, seg.hookPos);
			Graphics()->LinesDraw(&Line, 1);
		};
		if(LineSize > 0)
		{
			Graphics()->QuadsBegin();
			for(const RtPfHookSeg &seg : vSegs)
				if(seg.tick >= playIdx)
					fnHookQuad(seg, ConfigAlpha);
			for(const RtPfHookSeg &seg : vSegs)
				if(seg.tick < playIdx)
					fnHookQuad(seg, ConfigAlpha * 0.5f);
			for(const RtPfHookSeg &seg : m_RtPfPassedHookSegs)
				fnHookQuad(seg, ConfigAlpha * 0.5f);
			Graphics()->QuadsEnd();
		}
		else
		{
			Graphics()->LinesBegin();
			for(const RtPfHookSeg &seg : vSegs)
				if(seg.tick >= playIdx)
					fnHookLine(seg, ConfigAlpha);
			for(const RtPfHookSeg &seg : vSegs)
				if(seg.tick < playIdx)
					fnHookLine(seg, ConfigAlpha * 0.5f);
			for(const RtPfHookSeg &seg : m_RtPfPassedHookSegs)
				fnHookLine(seg, ConfigAlpha * 0.5f);
			Graphics()->LinesEnd();
		}
	}

	// ── Show Previous Path — already reproduced path, alpha/2 ──
	if(g_Config.m_KxRtPfShowPrevPath && m_RtPfPassedPath.size() >= 2)
	{
		const float PrevAlpha = ConfigAlpha * 0.5f;
		if(LineSize > 0)
		{
			Graphics()->QuadsBegin();
			for(size_t i = 1; i < m_RtPfPassedPath.size(); i++)
			{
				vec2 p0 = m_RtPfPassedPath[i - 1];
				vec2 p1 = m_RtPfPassedPath[i];
				vec2 Dir = normalize(p1 - p0);
				vec2 Perp = vec2(Dir.y, -Dir.x) * HalfWidth;
				IGraphics::CFreeformItem Quad(
					p0.x - Perp.x, p0.y - Perp.y,
					p0.x + Perp.x, p0.y + Perp.y,
					p1.x - Perp.x, p1.y - Perp.y,
					p1.x + Perp.x, p1.y + Perp.y);
				ColorRGBA c = fnSegColor(distance(p0, p1), (int)i - 1);
				Graphics()->SetColor(c.r, c.g, c.b, PrevAlpha);
				Graphics()->QuadsDrawFreeform(&Quad, 1);
			}
			Graphics()->QuadsEnd();
		}
		else
		{
			Graphics()->LinesBegin();
			for(size_t i = 1; i < m_RtPfPassedPath.size(); i++)
			{
				vec2 p0 = m_RtPfPassedPath[i - 1];
				vec2 p1 = m_RtPfPassedPath[i];
				ColorRGBA c = fnSegColor(distance(p0, p1), (int)i - 1);
				Graphics()->SetColor(c.r, c.g, c.b, PrevAlpha);
				IGraphics::CLineItem Line(p0, p1);
				Graphics()->LinesDraw(&Line, 1);
			}
			Graphics()->LinesEnd();
		}
	}

	// ── Show Path — the FUTURE portion of the plan (passed part trimmed) ──
	// While the search still runs, vPath holds the worker's live preview and
	// playIdx is 0, so the same loop draws the growing preview path.
	if(g_Config.m_KxRtPfShowPath && playIdx + 1 < (int)vPath.size())
	{
		// The live preview is in-progress: draw it dimmer so it reads as
		// "still searching" instead of a finished plan.
		const float PathAlpha = ShowingPreview ? ConfigAlpha * 0.65f : ConfigAlpha;
		if(LineSize > 0)
		{
			Graphics()->QuadsBegin();
			for(int t = playIdx + 1; t < (int)vPath.size(); t++)
			{
				vec2 p0 = vPath[t - 1];
				vec2 p1 = vPath[t];
				vec2 Dir = normalize(p1 - p0);
				vec2 Perp = vec2(Dir.y, -Dir.x) * HalfWidth;
				IGraphics::CFreeformItem Quad(
					p0.x - Perp.x, p0.y - Perp.y,
					p0.x + Perp.x, p0.y + Perp.y,
					p1.x - Perp.x, p1.y - Perp.y,
					p1.x + Perp.x, p1.y + Perp.y);
				ColorRGBA c = fnSegColor(distance(p0, p1), t - 1);
				Graphics()->SetColor(c.r, c.g, c.b, PathAlpha);
				Graphics()->QuadsDrawFreeform(&Quad, 1);
			}
			Graphics()->QuadsEnd();
		}
		else
		{
			Graphics()->LinesBegin();
			for(int t = playIdx + 1; t < (int)vPath.size(); t++)
			{
				vec2 p0 = vPath[t - 1];
				vec2 p1 = vPath[t];
				ColorRGBA c = fnSegColor(distance(p0, p1), t - 1);
				Graphics()->SetColor(c.r, c.g, c.b, PathAlpha);
				IGraphics::CLineItem Line(p0, p1);
				Graphics()->LinesDraw(&Line, 1);
			}
			Graphics()->LinesEnd();
		}
	}
}
