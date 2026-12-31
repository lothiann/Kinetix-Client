#include <engine/keys.h>

#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>
#include <game/client/components/kinetix/rt_pathfinder/rt_pathfinder_simulation.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace
{
	vec2 RtPfClampTarget(vec2 Target, int Width, int Height)
	{
		// GameLayerClipped rounds to whole pixels first. The camera can
		// reach the first lethal pixel on either side; aim one pixel inside.
		constexpr float Min = -201.0f * 32.0f + 1.0f;
		return vec2(std::clamp(Target.x, Min, (Width + 201) * 32.0f - 1.0f),
			std::clamp(Target.y, Min, (Height + 201) * 32.0f - 1.0f));
	}

	std::array<int, 10> RtPfSimulationConfig()
	{
		return {g_Config.m_SvDeepfly, g_Config.m_SvFreezeDelay, g_Config.m_SvHit, g_Config.m_SvDraggerRange,
			g_Config.m_ClAntiPingPlayers, g_Config.m_SvOldTeleportHook, g_Config.m_SvOldTeleportWeapons,
			g_Config.m_ClAntiPingPreInput, g_Config.m_ClPredictFreeze, g_Config.m_ClPredictDummy};
	}

	bool RtPfSameInputCounters(const CNetObj_PlayerInput &A, const CNetObj_PlayerInput &B)
	{
		return A.m_Fire == B.m_Fire && A.m_NextWeapon == B.m_NextWeapon &&
		       A.m_PrevWeapon == B.m_PrevWeapon && A.m_WantedWeapon == B.m_WantedWeapon &&
		       A.m_PlayerFlags == B.m_PlayerFlags;
	}

	CBotNet::PfAState RtPfCharacterState(const CCharacter &Character)
	{
		const CCharacterCore &Core = *Character.Core();
		return {Core.m_Pos, Core.m_Vel, Core.m_HookPos, Core.m_HookDir,
			Core.m_HookState, Core.m_HookTick, Core.m_Jumped, Core.m_JumpedTotal};
	}

	bool RtPfMatchesExactState(const CCharacter &Character, const CBotNet::PfAState &State, int Freeze)
	{
		const CCharacterCore &Core = *Character.Core();
		return Core.m_Pos == State.Pos && Core.m_Vel == State.Vel &&
		       Core.m_HookState == State.HookState && Core.m_HookPos == State.HookPos &&
		       Core.m_HookDir == State.HookDir && Core.m_HookTick == State.HookTick &&
		       Core.m_Jumped == State.Jumped && Core.m_JumpedTotal == State.JumpedTotal &&
		       Character.m_FreezeTime == Freeze;
	}

	void RtPfFilterPlayers(CGameWorld &World, int LocalId, bool PredictPlayers)
	{
		if(PredictPlayers)
			return;
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
			if(Id != LocalId)
				delete World.GetCharacterById(Id);
	}

	std::vector<CBotNet::SRtPfExternalInput> RtPfCaptureExternalInputs(CGameClient &Game, IClient &Client, int LocalId, int StartTick, int InputTick)
	{
		std::vector<CBotNet::SRtPfExternalInput> vInputs;
		std::array<bool, MAX_CLIENTS> aLocal{};
		const bool PredictDummies = Game.PredictDummy();
		if(LocalId >= 0 && LocalId < MAX_CLIENTS)
			aLocal[LocalId] = true;
		for(int Dummy = 0; Dummy < MAX_DUMMIES; ++Dummy)
		{
			if(Dummy == g_Config.m_ClDummy || (Dummy != 0 && !Client.DummyConnected(Dummy)))
				continue;
			const int Id = Game.m_aLocalIds[Dummy];
			if(Id < 0 || Id >= MAX_CLIENTS || aLocal[Id])
				continue;
			aLocal[Id] = true;
			if(PredictDummies && Game.m_PredictedWorld.GetCharacterById(Id))
				if(const auto *pInput = reinterpret_cast<const CNetObj_PlayerInput *>(Client.GetInput(InputTick, Dummy)))
					vInputs.push_back({Id, -1, *pInput});
		}
		if(g_Config.m_ClAntiPingPreInput)
			for(int Id = 0; Id < MAX_CLIENTS; ++Id)
			{
				if(aLocal[Id] || !Game.m_PredictedWorld.GetCharacterById(Id))
					continue;
				for(const auto &PreInput : Game.m_aClients[Id].m_aPreInputs)
				{
					if(PreInput.m_IntendedTick <= StartTick || PreInput.m_IntendedTick > StartTick + 200)
						continue;
					CNetObj_PlayerInput Input{};
					Input.m_Direction = PreInput.m_Direction;
					Input.m_TargetX = PreInput.m_TargetX;
					Input.m_TargetY = PreInput.m_TargetY;
					Input.m_Jump = PreInput.m_Jump;
					Input.m_Fire = PreInput.m_Fire;
					Input.m_Hook = PreInput.m_Hook;
					Input.m_WantedWeapon = PreInput.m_WantedWeapon;
					Input.m_NextWeapon = PreInput.m_NextWeapon;
					Input.m_PrevWeapon = PreInput.m_PrevWeapon;
					vInputs.push_back({Id, PreInput.m_IntendedTick, Input});
				}
			}
		std::sort(vInputs.begin(), vInputs.end(), [](const auto &A, const auto &B) {
			return A.Tick != B.Tick ? A.Tick < B.Tick : A.ClientId < B.ClientId;
		});
		return vInputs;
	}

	bool RtPfSameExternalInputs(const std::vector<CBotNet::SRtPfExternalInput> &A, const std::vector<CBotNet::SRtPfExternalInput> &B)
	{
		return A.size() == B.size() && std::equal(A.begin(), A.end(), B.begin(), [](const auto &Left, const auto &Right) {
			const auto &L = Left.Input;
			const auto &R = Right.Input;
			return Left.ClientId == Right.ClientId && Left.Tick == Right.Tick &&
			       L.m_Direction == R.m_Direction && L.m_TargetX == R.m_TargetX && L.m_TargetY == R.m_TargetY &&
			       L.m_Jump == R.m_Jump && L.m_Fire == R.m_Fire && L.m_Hook == R.m_Hook &&
			       L.m_PlayerFlags == R.m_PlayerFlags && L.m_WantedWeapon == R.m_WantedWeapon &&
			       L.m_NextWeapon == R.m_NextWeapon && L.m_PrevWeapon == R.m_PrevWeapon;
		});
	}

	std::vector<int> RtPfPredictionContext(CGameClient &Game, IClient &Client)
	{
		CGameWorld &World = Game.m_PredictedWorld;
		const auto &Config = World.m_WorldConfig;
		std::vector<int> vContext{g_Config.m_ClDummy, World.m_LocalClientId, Game.PredictDummy(),
			Config.m_IsDDRace, Config.m_IsVanilla, Config.m_IsFNG, Config.m_InfiniteAmmo,
			Config.m_PredictTiles, Config.m_PredictFreeze, Config.m_PredictWeapons,
			Config.m_PredictDDRace, Config.m_IsSolo, Config.m_UseTuneZones,
			Config.m_BugDDRaceInput, Config.m_NoWeakHookAndBounce, Config.m_PredictTeleports,
			Config.m_OldLaser, Config.m_KxAfNoDeathContact, World.m_Teams.m_NumDDRaceTeams};
		for(int Dummy = 0; Dummy < MAX_DUMMIES; ++Dummy)
			vContext.push_back((Dummy == 0 || Client.DummyConnected(Dummy)) ? Game.m_aLocalIds[Dummy] : -1);
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			CCharacter *pCharacter = World.GetCharacterById(Id);
			vContext.push_back(pCharacter != nullptr);
			vContext.push_back(World.m_Teams.Team(Id));
			vContext.push_back(World.m_Teams.GetSolo(Id));
			if(pCharacter)
			{
				const CCharacterCore &Core = *pCharacter->Core();
				vContext.insert(vContext.end(), {pCharacter->m_IsLocal, pCharacter->m_GameTeam,
									Core.m_Solo, Core.m_Super, Core.m_Invincible, Core.m_CollisionDisabled, Core.m_HookHitDisabled});
			}
		}
		for(int Zone = 0; Zone < TuneZone::NUM; ++Zone)
		{
			const int *pTuning = World.TuningList()[Zone].NetworkArray();
			vContext.insert(vContext.end(), pTuning, pTuning + CTuningParams::Num());
		}
		return vContext;
	}
} // namespace

// =========================================================
// REAL-TIME PATHFINDER — state machine, playback, flow field
// =========================================================
// The RT controller owns replanning roots, buffered playback, editors, and
// visualization. Its worker uses the shared Pathfinder tree search.
// Inputs are applied through CControls::SnapInput -> ApplyRtPfRealInput.
//
// Thread-safety contract: the main thread owns playback state; the worker
// writes only the output mailbox. Both use m_RtPfDataMutex for shared data.
// =========================================================

// Join the worker before its search state is reset. Main thread only.
void CBotNet::RtPfThreadStop()
{
	if(!m_RtPfThread.joinable())
		return;
	m_RtPfThreadCancel.store(true);
	m_RtPfBufferChanged.notify_one();
	m_RtPfThread.join();
	m_RtPfThreadRunning.store(false);
	m_RtPfThreadCancel.store(false);
	// worker joined — the sim world belongs to the main thread again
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
void CBotNet::RtPfResetRun(bool PredictionCompleted)
{
	const bool WasRunning = m_RtPfState == 1;
	const int LastSentTick = m_RtPfLastSentTick;
	const CNetObj_PlayerInput LastSentInput = m_RtPfLastSentInput;
	// join any previous worker first — after this point we own all RT state
	RtPfStop();
	PfInfoClear(true);
	m_RtPfInfoRunId = 0;
	if(WasRunning)
	{
		m_RtPfLastSentTick = LastSentTick;
		m_RtPfLastSentInput = LastSentInput;
	}
	m_RtPfRunMode = pf_clamp(g_Config.m_KxRtPfMode, 0, 3);
	m_RtPfBufferLimit = g_Config.m_KxRtPfFutureLimit ? pf_clamp(g_Config.m_KxRtPfFutureTicks, 1, 300) : 0;
	m_RtPfEffortSetting = g_Config.m_KxRtPfEffort;
	const int InitialEffort = pf_clamp(m_RtPfEffortSetting, 0, 5);
	m_RtPfAStar.Run.Algorithm = 0;
	m_RtPfAStar.Run.Raceline = g_Config.m_KxRtPfAlgorithm == 0;
	m_RtPfAStar.Run.UseWeapons = m_RtPfAStar.Run.Raceline && g_Config.m_KxRtPfUseWeapons != 0;
	m_RtPfAStar.Run.Threads = pf_clamp(g_Config.m_KxRtPfThreads, 1, 32);
	m_RtPfAStar.Run.Performance = pf_clamp(g_Config.m_KxRtPfPerf, 1, 100);
	m_RtPfAStar.Run.RtBudgetMs = g_Config.m_KxRtPfBudgetMs;
	m_RtPfAStar.Run.RtPerformance = g_Config.m_KxRtPfPerf;
	m_RtPfAStar.Run.RtMemoryMb = g_Config.m_KxRtPfMemoryMb;
	m_RtPfAStar.Run.RtCommitTicks = g_Config.m_KxRtPfCommitTicks;
	m_RtPfAStar.Run.RtPlayerPrediction = g_Config.m_KxRtPfPlayerPrediction != 0;
	m_RtPfSimulationConfig = RtPfSimulationConfig();
	m_RtPfAStar.Run.Effort = InitialEffort;
	m_RtPfAStar.Run.NodeBudget = 600000;
	m_RtPfAStar.Run.FreezeSupport = 0;
	m_RtPfAStar.Run.ExactGoal = false;
	m_RtPfAStar.Run.LegacyPreview = false;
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
	m_RtPfLocalID = LocalID;
	if(!PredictionCompleted)
	{
		m_RtPfStartPending = true;
		m_RtPfState = 1;
		return;
	}

	RtPfEnsureEditorGrids();
	// Point solvers build their own guide on the worker. Running a full
	// finish flood here can itself make the next input miss its tick.
	if(m_RtPfRunMode == 0 || g_Config.m_KxRtPfShowField)
		RtPfComputeFlowField();
	if(m_RtPfRunMode == 0 && RtPfActiveFinishTiles().empty())
	{
		dbg_msg("rtpathfinder", "RtPfResetRun: no finish tiles (paint custom finish tiles or play a map with finish)");
		return;
	}

	// Snapshot the complete native world between prediction ticks.
	m_RtPfLocalID = LocalID;
	m_RtPfAStar.BaseWorld = std::make_unique<CGameWorld>();
	if(!m_RtPfAStar.BaseWorld->CopyWorldForSimulation(pGame->m_PredictedWorld))
	{
		dbg_msg("rtpathfinder", "cannot capture the native prediction world");
		return;
	}
	RtPfFilterPlayers(*m_RtPfAStar.BaseWorld, LocalID, m_RtPfAStar.Run.RtPlayerPrediction);
	if(m_RtPfAStar.Run.Raceline)
		PfPrepareRacelineWorld(*m_RtPfAStar.BaseWorld, LocalID);
	m_RtPfModelInputs = m_RtPfAStar.Run.RtPlayerPrediction ?
				    RtPfCaptureExternalInputs(*pGame, *Client(), LocalID, pGame->m_PredictedWorld.GameTick(), pGame->m_PredictedWorld.GameTick() + 1) :
				    std::vector<SRtPfExternalInput>{};
	m_RtPfAStar.PendingIncrementalInputs = m_RtPfModelInputs;
	m_RtPfModelContext = RtPfPredictionContext(*pGame, *Client());
	m_RtPfAStar.Run.pSearch = &m_RtPfAStar.Search;
	m_RtPfAStar.Run.pBaseWorld = m_RtPfAStar.BaseWorld.get();
	m_RtPfAStar.Run.ppOwnedSimWorld = &m_RtPfAStar.SimWorld;
	m_RtPfAStar.Run.LocalID = LocalID;
	m_RtPfAStar.Run.pGoalTiles = &m_RtPfAStar.GoalTiles;
	m_RtPfAStar.GoalTiles = RtPfActiveFinishTiles();
	m_RtPfAStar.FlowField.clear();
	if(m_RtPfRunMode == 0 && m_RtPfFlowField && m_MapWidth > 0 && m_MapHeight > 0)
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
			nullptr :
			m_RtPfAStar.CustomFinishGrid.data();
	m_RtPfAStar.Run.MapWidth = m_MapWidth;
	m_RtPfAStar.Run.MapHeight = m_MapHeight;
	PfCaptureOutsideTiles(m_RtPfAStar.Run, m_RtPfForbiddenTiles, m_RtPfCustomFinishTiles);
	m_RtPfAStar.Run.pExpandCount = &m_RtPfAStar.ExpandCount;
	m_RtPfAStar.Run.pBestH = &m_RtPfAStar.BestH;
	m_RtPfAStar.Run.pRootH = &m_RtPfAStar.RootH;
	m_RtPfAStar.Run.pDataMutex = &m_RtPfAStar.DataMutex;
	m_RtPfAStar.Run.FastSim = g_Config.m_KxPfFastSim;
	m_RtPfAStar.Run.ChunkSize = 5;
	m_RtPfAStar.Run.PolishPasses = 0;
	// Live during-search preview: the worker draws the path to its best open
	// node into the RT mailbox (same visual feedback as the Pathfinder tab).
	m_RtPfAStar.Run.pPreviewPath = &m_RtPfPreviewPath;
	m_RtPfAStar.Run.pPreviewMutex = &m_RtPfDataMutex;
	m_RtPfAStar.Run.LivePrefix = true;
	m_RtPfAStar.Run.pOwner = this;
	m_RtPfAStar.Run.LiveBufferLimit = m_RtPfBufferLimit;
	// reset the plan + history on the MAIN thread and post the run's root to
	// the worker (the worker never touches shared RT variables — it only
	// generates path data)
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		m_RtPfInputs.clear();
		m_RtPfExpectedStates.clear();
		m_RtPfExpectedFreeze.clear();
		m_RtPfOutStates.clear();
		m_RtPfOutFreeze.clear();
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
		m_RtPfFreeCamLastCheck = 0;
		if(Mode == 1)
		{
			m_RtPfTargetPoint = RtPfClampTarget(pGame->m_Controls.m_aTargetPos[g_Config.m_ClDummy], m_MapWidth, m_MapHeight);
			m_RtPfTargetValid = true;
		}
		else if(Mode == 3)
		{
			if(!pGame->m_Camera.RtFreeCamActive())
				pGame->m_Camera.MoveRtFreeCam(vec2(0.0f, 0.0f));
			m_RtPfTargetPoint = RtPfClampTarget(pGame->m_Camera.RtFreeCamPos(), m_MapWidth, m_MapHeight);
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
		m_RtPfAnchorTick = pGame->m_PredictedWorld.GameTick();
		m_RtPfWorkTick.store(m_RtPfAnchorTick, std::memory_order_relaxed);
		m_RtPfAStar.Run.SimStartTick = m_RtPfAnchorTick;
		m_RtPfFollowing = false;
		m_RtPfAnchorPosted = true;
		m_RtPfSearchDone.store(false, std::memory_order_relaxed);
		m_RtPfRebuildPending.store(true);
		m_RtPfPlayIdx = 0;
		++m_RtPfEpoch;
		m_RtPfInfoRunId = PfInfoBegin(true);
		m_RtPfAStar.Run.InfoRunId = m_RtPfInfoRunId;
		m_RtPfStartupInputs.clear();
		m_RtPfOutRoot = {};
		m_RtPfStartRoot = {};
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

	const char *pRtFlowStatus = m_RtPfRunMode == 0 ? "unavailable" : "point target";
	if(m_RtPfRunMode == 0 && m_RtPfFlowField)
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
	m_RtPfAStar.PendingBaseWorld.reset();
	m_RtPfAStar.PendingIncrementalSnapshot.reset();
	m_RtPfAStar.PendingIncrementalInputs.clear();
	m_RtPfAStar.ExternalInputs.clear();
	m_RtPfModelInputs.clear();
	m_RtPfModelContext.clear();
	m_RtPfAStar.Run.GoalIdx = -1;
	m_RtPfLocalID = -1;
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		m_RtPfInputs.clear();
		m_RtPfExpectedStates.clear();
		m_RtPfExpectedFreeze.clear();
		m_RtPfOutStates.clear();
		m_RtPfOutFreeze.clear();
		m_RtPfPath.clear();
		m_RtPfHookSegs.clear();
		m_RtPfOutInputs.clear();
		m_RtPfOutPath.clear();
		m_RtPfOutSegs.clear();
		m_RtPfPlayIdx = 0;
		m_RtPfWorkTick.store(-1, std::memory_order_relaxed);
		m_RtPfFollowing = false;
		m_RtPfStartupInputs.clear();
		m_RtPfOutRoot = {};
		m_RtPfStartRoot = {};
		m_RtPfFreshRootRequested.store(false, std::memory_order_relaxed);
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
	m_RtPfStartPending = false;
	m_RtPfLastSentTick = -1;
	m_RtPfState = 0;
	m_RtPfAStar.Run.pSimWorld = nullptr;
	m_RtPfAStar.Run.pBaseWorld = nullptr;
	m_RtPfAStar.Run.pPreviewPath = nullptr;
	m_RtPfAStar.Run.pPreviewMutex = nullptr;
	m_RtPfAStar.Run.pFlowField = nullptr;
	m_RtPfAStar.Run.pForbiddenGrid = nullptr;
	m_RtPfAStar.Run.pCustomFinishGrid = nullptr;
	m_RtPfAStar.Run.pGoalTiles = nullptr;
	m_RtPfAStar.Run.pRtExternalInputs = nullptr;
	PfInfoFinish(true, m_RtPfInfoRunId, PfInfoRetainedBytes(true));
	if(!m_MapGridLoaded)
	{
		PfInfoClear(true);
		m_RtPfInfoRunId = 0;
	}
}

// The worker has already reserved buffer space for these playable inputs.
void CBotNet::RtPfCommitSearchOutput()
{
	if(!m_RtPfOutValid || m_RtPfRebuildPending.load(std::memory_order_relaxed) ||
		m_RtPfThreadCancel.load(std::memory_order_relaxed))
		return;
	if(m_RtPfOutRoot.Epoch != m_RtPfEpoch ||
		m_RtPfOutRoot.Offset != m_RtPfOutTruncateTo ||
		m_RtPfOutTruncateTo < m_RtPfPlayIdx || m_RtPfOutTruncateTo > (int)m_RtPfInputs.size() ||
		(int64_t)m_RtPfOutRoot.Tick != (int64_t)m_RtPfAnchorTick + m_RtPfOutRoot.Offset ||
		m_RtPfOutPath.size() != m_RtPfOutInputs.size() ||
		m_RtPfOutStates.size() != m_RtPfOutInputs.size() ||
		m_RtPfOutFreeze.size() != m_RtPfOutInputs.size() ||
		(!m_RtPfReady && (!m_RtPfAnchorPosted ||
					 m_RtPfOutRoot.Offset != (int)m_RtPfStartupInputs.size() ||
					 m_RtPfOutRoot.Offset != m_RtPfPlayIdx)))
	{
		m_RtPfOutValid = false;
		m_RtPfOutTruncateTo = -1;
		m_RtPfOutInputs.clear();
		m_RtPfOutPath.clear();
		m_RtPfOutSegs.clear();
		m_RtPfOutStates.clear();
		m_RtPfOutFreeze.clear();
		m_RtPfSearchDone.store(false, std::memory_order_relaxed);
		return;
	}
	if(m_RtPfOutTruncateTo >= 0)
	{
		const int Keep = m_RtPfOutTruncateTo;
		m_RtPfInputs.resize(Keep);
		if((int)m_RtPfExpectedStates.size() > Keep)
			m_RtPfExpectedStates.resize(Keep);
		if((int)m_RtPfExpectedFreeze.size() > Keep)
			m_RtPfExpectedFreeze.resize(Keep);
		if((int)m_RtPfPath.size() > Keep + 1)
			m_RtPfPath.resize(Keep + 1);
		m_RtPfHookSegs.erase(std::remove_if(m_RtPfHookSegs.begin(), m_RtPfHookSegs.end(),
					     [Keep](const RtPfHookSeg &Seg) { return Seg.tick >= Keep; }),
			m_RtPfHookSegs.end());
		m_RtPfOutTruncateTo = -1;
	}
	if(!m_RtPfReady)
		m_RtPfStartRoot = m_RtPfOutRoot;
	const int Begin = (int)m_RtPfInputs.size();
	m_RtPfInputs.insert(m_RtPfInputs.end(), m_RtPfOutInputs.begin(), m_RtPfOutInputs.end());
	m_RtPfExpectedStates.insert(m_RtPfExpectedStates.end(), m_RtPfOutStates.begin(), m_RtPfOutStates.end());
	m_RtPfExpectedFreeze.insert(m_RtPfExpectedFreeze.end(), m_RtPfOutFreeze.begin(), m_RtPfOutFreeze.end());
	m_RtPfOutStates.clear();
	m_RtPfOutFreeze.clear();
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
// check. Native playback is checked after each completed prediction,
// including corrections at the same tick. History remains once per tick.
void CBotNet::UpdateRtPathfinder(bool PredictionCompleted)
{
	if(m_RtPfState != 1)
		return;
	if(m_RtPfStartPending)
	{
		if(PredictionCompleted)
			RtPfResetRun(true);
		return;
	}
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
		if(!m_RtPfFreshRootRequested.load(std::memory_order_relaxed))
			RtPfCommitSearchOutput();
	}
	// Network input may have arrived before this frame's prediction. Only
	// acknowledge a new model once the world has incorporated that input.
	if(!PredictionCompleted)
		return;

	// Match the plan against the world that actually consumed this tick's input.
	const int Tick = pGame->m_PredictedWorld.GameTick();
	const bool NewTick = Tick != m_RtPfLastProcessedTick;
	if(Tick != Client()->PredGameTick(g_Config.m_ClDummy))
		return;
	m_RtPfLastProcessedTick = Tick;
	m_RtPfWorkTick.store(Tick, std::memory_order_relaxed);

	const int LocalID = pGame->m_Snap.m_LocalClientId;
	const int BufferLimit = g_Config.m_KxRtPfFutureLimit ? pf_clamp(g_Config.m_KxRtPfFutureTicks, 1, 300) : 0;
	if(LocalID != m_RtPfLocalID || m_RtPfRunMode != g_Config.m_KxRtPfMode ||
		m_RtPfEffortSetting != g_Config.m_KxRtPfEffort ||
		m_RtPfAStar.Run.Raceline != (g_Config.m_KxRtPfAlgorithm == 0) ||
		m_RtPfAStar.Run.UseWeapons != (g_Config.m_KxRtPfAlgorithm == 0 && g_Config.m_KxRtPfUseWeapons != 0) ||
		m_RtPfAStar.Run.Threads != pf_clamp(g_Config.m_KxRtPfThreads, 1, 32) ||
		m_RtPfAStar.Run.Performance != pf_clamp(g_Config.m_KxRtPfPerf, 1, 100) ||
		m_RtPfAStar.Run.FastSim != g_Config.m_KxPfFastSim ||
		m_RtPfAStar.Run.RtPlayerPrediction != (g_Config.m_KxRtPfPlayerPrediction != 0) ||
		m_RtPfAStar.Run.RtCommitTicks != g_Config.m_KxRtPfCommitTicks ||
		m_RtPfSimulationConfig != RtPfSimulationConfig() ||
		m_RtPfBufferLimit != BufferLimit ||
		((m_RtPfRunMode == 2 || m_RtPfRunMode == 3) && m_RtPfAStar.Run.GoalRadius != (float)g_Config.m_KxRtPfStandRadius))
	{
		RtPfResetRun(PredictionCompleted);
		return;
	}
	CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(LocalID);
	if(!pChar)
	{
		RtPfStop();
		return;
	}
	const CCharacterCore &Core = pChar->GetCore();
	auto CapturePendingWorld = [&]() {
		auto pWorld = std::make_unique<CGameWorld>();
		if(!pWorld->CopyWorldForSimulation(pGame->m_PredictedWorld))
		{
			m_RtPfThreadCancel.store(true, std::memory_order_relaxed);
			return false;
		}
		RtPfFilterPlayers(*pWorld, LocalID, m_RtPfAStar.Run.RtPlayerPrediction);
		if(m_RtPfAStar.Run.Raceline)
			PfPrepareRacelineWorld(*pWorld, LocalID);
		m_RtPfAStar.PendingBaseWorld = std::move(pWorld);
		m_RtPfModelInputs = m_RtPfAStar.Run.RtPlayerPrediction ?
					    RtPfCaptureExternalInputs(*pGame, *Client(), LocalID, Tick, Tick + 1) :
					    std::vector<SRtPfExternalInput>{};
		m_RtPfAStar.PendingIncrementalInputs = m_RtPfModelInputs;
		m_RtPfModelContext = RtPfPredictionContext(*pGame, *Client());
		m_RtPfFollowing = false;
		++m_RtPfEpoch;
		m_RtPfInfoRunId = PfInfoBegin(true);
		m_RtPfStartupInputs.clear();
		m_RtPfOutRoot = {};
		m_RtPfStartRoot = {};
		return true;
	};
	const int TargetMode = m_RtPfRunMode;
	vec2 CurrentTarget = Core.m_Pos;
	bool TargetValid = TargetMode == 0;
	if(TargetMode == 1)
	{
		CurrentTarget = RtPfClampTarget(pGame->m_Controls.m_aTargetPos[g_Config.m_ClDummy], m_MapWidth, m_MapHeight);
		TargetValid = true;
	}
	else if(TargetMode == 3)
	{
		CurrentTarget = RtPfClampTarget(pGame->m_Camera.RtFreeCamPos(), m_MapWidth, m_MapHeight);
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
	// Only the main thread writes the target. Post it together with the new
	// epoch below. Coalesce moving goals so the worker can produce a suffix.
	const float Radius = m_RtPfAStar.Run.GoalRadius;
	const float Shift = distance(CurrentTarget, m_RtPfTargetPoint);
	const float Remaining = distance(Core.m_Pos, m_RtPfTargetPoint);
	const bool AtTarget = TargetMode != 0 && (!TargetValid || distance(Core.m_Pos, CurrentTarget) <= Radius);
	const int64_t Now = time_get();
	const bool CheckMovement = m_RtPfFreeCamLastCheck == 0 || Now - m_RtPfFreeCamLastCheck >= time_freq() / 10;
	const bool Moved = Shift >= std::clamp(Radius * 0.5f, 1.0f, 64.0f) || AtTarget != (Remaining <= Radius);
	const bool TargetChanged = TargetMode != 0 && (TargetValid != m_RtPfTargetValid || (TargetValid && CheckMovement && Moved));
	auto PostTarget = [&]() {
		if(TargetMode != 0)
		{
			m_RtPfTargetPoint = CurrentTarget;
			m_RtPfTargetValid = TargetValid;
			m_RtPfFreeCamLastCheck = Now;
		}
	};
	// Capture player inputs when anchoring. Once playback starts, new pre-inputs
	// are not evidence of a deviation, and a world has no fixed expiry tick.
	const bool ExternalInputsChanged = !m_RtPfReady && m_RtPfAStar.Run.RtPlayerPrediction &&
					   !RtPfSameExternalInputs(m_RtPfModelInputs, RtPfCaptureExternalInputs(*pGame, *Client(), LocalID, m_RtPfAnchorTick, Tick + 1));
	const bool ContextChanged = m_RtPfModelContext != RtPfPredictionContext(*pGame, *Client());

	// ── Finish: the live tee reached a finish tile — the run is complete.
	if(TargetMode == 0 && RtPfIsAtFinishPos(Core.m_Pos))
	{
		dbg_msg("rtpathfinder", "finish reached — run complete");
		RtPfStop();
		return;
	}
	// Missed ticks, an exhausted buffer or a counter mismatch invalidate the
	// prediction, not the map or the worker. Leave the old search cancelled
	// until the replacement snapshot is posted under the same mailbox lock.
	if(m_RtPfFreshRootRequested.load(std::memory_order_relaxed))
	{
		std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
		m_RtPfReady = false;
		m_RtPfAnchorPosted = false;
	}

	// ── Keep one search alive per root while braking. Reposting the root every
	// predicted tick would continually reset A*/Beam before it can finish.
	// If a completed plan's root no longer matches the live state, the block
	// below posts one fresh root; otherwise playback can start from that plan.
	if(!m_RtPfReady)
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		const bool SearchExhausted = m_RtPfSearchDone.load(std::memory_order_relaxed) &&
					     m_RtPfInputs.size() <= (size_t)m_RtPfPlayIdx;
		// A stationary, unreachable point must not launch an identical
		// search every prediction tick. Retry on movement or model change.
		const bool SameRoot = SearchExhausted && TargetMode != 0 && !Moved && TargetValid == m_RtPfTargetValid &&
				      !ContextChanged && !ExternalInputsChanged && RtPfMatchesExactState(*pChar, m_RtPfRebuildCore, m_RtPfRebuildFreeze);
		if(SearchExhausted && !m_RtPfFreshRootRequested.load(std::memory_order_relaxed) &&
			((!TargetValid && !TargetChanged) || (SameRoot && !AtTarget)))
		{
			// No search to catch up with. Resume from a fresh world on exit.
			m_RtPfAnchorPosted = false;
			return;
		}
		if(m_RtPfAnchorPosted && !ExternalInputsChanged && !ContextChanged && !TargetChanged && !SearchExhausted &&
			Tick >= m_RtPfAnchorTick && (int64_t)Tick <= (int64_t)m_RtPfAnchorTick + (int64_t)m_RtPfStartupInputs.size())
		{
			const int Depth = Tick - m_RtPfAnchorTick;
			if(Depth > 0)
			{
				m_RtPfPath[Depth] = Core.m_Pos;
				m_RtPfExpectedStates[Depth - 1] = RtPfCharacterState(*pChar);
				m_RtPfExpectedFreeze[Depth - 1] = pChar->m_FreezeTime;
			}
			// The stamp describes the modeled root after the actual braking
			// prefix. A mismatch requests a new complete world snapshot.
			if(m_RtPfStartRoot.Epoch != m_RtPfEpoch || m_RtPfStartRoot.Tick != Tick ||
				RtPfMatchesExactState(*pChar, m_RtPfStartRoot.State, m_RtPfStartRoot.Freeze))
				return;
			m_RtPfAnchorPosted = false;
		}
		PostTarget();
		m_RtPfInputs.clear();
		m_RtPfExpectedStates.clear();
		m_RtPfExpectedFreeze.clear();
		m_RtPfOutStates.clear();
		m_RtPfOutFreeze.clear();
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
		if(!CapturePendingWorld())
			return;
		m_RtPfAnchorPosted = true;
		m_RtPfSearchDone.store(false, std::memory_order_relaxed);
		m_RtPfRebuildPending.store(true);
		m_RtPfFreshRootRequested.store(false, std::memory_order_relaxed);
		m_RtPfBufferChanged.notify_one();
		return;
	}

	// history — the already reproduced path (Show Previous Path)
	if(NewTick && (m_RtPfPassedPath.empty() || distance(m_RtPfPassedPath.back(), Core.m_Pos) > 0.001f))
		m_RtPfPassedPath.push_back(Core.m_Pos);
	if(NewTick && Core.m_HookState == HOOK_GRABBED && m_RtPfPrevHookState != HOOK_GRABBED)
		m_RtPfPassedHookSegs.push_back({Core.m_Pos, Core.m_HookPos, Tick});
	m_RtPfPrevHookState = Core.m_HookState;
	if(TargetMode != 0)
	{
		// Show Previous Path is a visual trail, not the input journal.
		if(m_RtPfPassedPath.size() > 8192)
			m_RtPfPassedPath.erase(m_RtPfPassedPath.begin(), m_RtPfPassedPath.begin() + 1024);
		if(m_RtPfPassedHookSegs.size() > 8192)
			m_RtPfPassedHookSegs.erase(m_RtPfPassedHookSegs.begin(), m_RtPfPassedHookSegs.begin() + 1024);
	}

	// The exact state stamp gates startup. During playback only a broken
	// timeline forces resynchronization; position corrections use Trigger.
	const int Index = m_RtPfLastInputIdx;
	// A second prediction of the retarget tick still describes the new root.
	const bool AtRoot = Tick == m_RtPfAnchorTick && m_RtPfPlayIdx == 0 && Index == -1;
	const bool HasState = Index >= 0 && (size_t)Index < m_RtPfExpectedStates.size() &&
			      (size_t)Index < m_RtPfExpectedFreeze.size() && (size_t)Index + 1 < m_RtPfPath.size();
	const bool MissingState = m_RtPfLastInputTick != Tick || (!AtRoot && !HasState);
	const vec2 Expected = HasState ? m_RtPfExpectedStates[Index].Pos : m_RtPfRebuildCore.Pos;
	const bool Reconstruct = !MissingState && g_Config.m_KxRtPfReconstruct &&
				 distance(Core.m_Pos, Expected) >= (float)g_Config.m_KxRtPfTrigger;
	// Exhausting a partial approach (or losing every safe continuation)
	// requests another search before playback releases the last hook.
	const bool Retry = TargetMode != 0 && TargetValid && m_RtPfSearchDone.load(std::memory_order_relaxed) &&
			   (int64_t)m_RtPfPlayIdx + std::max(1, m_RtPfAStar.Run.RtCommitTicks) >= (int64_t)m_RtPfInputs.size();
	if(TargetChanged || MissingState || ContextChanged || Reconstruct || Retry)
	{
		if(ContextChanged)
			dbg_msg("rtpathfinder", "prediction context changed, capturing a fresh root");
		else if(Reconstruct)
		{
			dbg_msg("rtpathfinder", "reconstruct tick %d: deviation %.1f (threshold %d), expected (%.0f,%.0f), live (%.0f,%.0f)",
				Tick, distance(Core.m_Pos, Expected), g_Config.m_KxRtPfTrigger,
				Expected.x, Expected.y, Core.m_Pos.x, Core.m_Pos.y);
		}
		else if(MissingState)
			dbg_msg("rtpathfinder", "missing playback state, capturing a fresh root");
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		if(Retry && !TargetChanged && !MissingState && !ContextChanged && !Reconstruct && m_RtPfOutValid)
			return;
		// Retain only future packets on their original absolute ticks. The
		// captured world already includes all sent inputs, including this tick.
		// This also allows reversing toward a point crossed earlier in the run.
		const size_t Played = m_RtPfPlayIdx;
		const size_t End = m_RtPfInputs.size();
		size_t Keep = 0;
		if((TargetChanged || Retry) && TargetValid && !MissingState && !ContextChanged && !Reconstruct &&
			m_RtPfLastSentTick == Tick && (int64_t)m_RtPfAnchorTick + m_RtPfPlayIdx == Tick &&
			Index == m_RtPfPlayIdx - 1 && Played < End && m_RtPfPath.size() == End + 1 &&
			m_RtPfExpectedStates.size() == End && m_RtPfExpectedFreeze.size() == End &&
			!m_RtPfFreshRootRequested.load(std::memory_order_relaxed))
		{
			const size_t Available = End - Played;
			const size_t Committed = std::min(Available, (size_t)std::max(0, m_RtPfAStar.Run.RtCommitTicks));
			Keep = Committed;
			// Replan the fraction displaced relative to the distance left.
			// A goal behind us or within the commit horizon needs only Keep.
			if(TargetChanged && !AtTarget && Shift < Remaining)
			{
				Keep += (size_t)((Available - Committed) * (1.0 - (double)Shift / Remaining));
				for(size_t i = 1; i < Keep; ++i)
					if(distance(m_RtPfPath[Played + i], CurrentTarget) <= Radius)
						Keep = std::max(i, Committed);
			}
		}
		PostTarget();
		auto Retain = [&](auto &vBuffer, size_t Extra = 0) {
			if(Keep)
			{
				vBuffer.resize(Played + Keep + Extra);
				vBuffer.erase(vBuffer.begin(), vBuffer.begin() + Played);
			}
			else
				vBuffer.clear();
		};
		Retain(m_RtPfInputs);
		Retain(m_RtPfExpectedStates);
		Retain(m_RtPfExpectedFreeze);
		Retain(m_RtPfPath, 1);
		if(Keep)
			m_RtPfPath.front() = Core.m_Pos;
		else
			m_RtPfPath.push_back(Core.m_Pos);
		m_RtPfHookSegs.erase(std::remove_if(m_RtPfHookSegs.begin(), m_RtPfHookSegs.end(), [&](const RtPfHookSeg &Seg) {
			return (size_t)Seg.tick < Played || (size_t)Seg.tick >= Played + Keep;
		}),
			m_RtPfHookSegs.end());
		for(auto &Seg : m_RtPfHookSegs)
			Seg.tick -= m_RtPfPlayIdx;
		m_RtPfOutStates.clear();
		m_RtPfOutFreeze.clear();
		m_RtPfOutInputs.clear();
		m_RtPfOutPath.clear();
		m_RtPfOutSegs.clear();
		m_RtPfPlayIdx = 0;
		m_RtPfLastInputIdx = -1;
		m_RtPfLastInputTick = Keep ? Tick : -1;
		m_RtPfOutValid = false;
		m_RtPfOutTruncateTo = -1;
		m_RtPfPreviewPath.clear();
		m_RtPfReady = Keep != 0;
		m_RtPfAnchorPosted = !m_RtPfReady;
		m_RtPfSearchDone.store(false, std::memory_order_relaxed);
		m_RtPfAnchorTick = Tick;
		m_RtPfRebuildCore = RtPfCharacterState(*pChar);
		m_RtPfRebuildFreeze = pChar->m_FreezeTime;
		if(!CapturePendingWorld())
			return;
		m_RtPfRebuildPending.store(true);
		m_RtPfBufferChanged.notify_one();
		return; // cursor stays at 0 — the fresh plan starts at the live position
	}

	// The main thread owns playback. Only shift the origin after consuming
	// the mailbox; a racing publication must still match the absolute tick.
	constexpr int Drop = 256;
	if(TargetMode != 0 && NewTick && m_RtPfPlayIdx >= Drop + 128 && Index == m_RtPfPlayIdx - 1 &&
		(int64_t)m_RtPfAnchorTick + m_RtPfPlayIdx == Tick)
	{
		std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
		if(!m_RtPfFollowing || m_RtPfRebuildPending.load(std::memory_order_relaxed))
			return;
		RtPfCommitSearchOutput();
		m_RtPfRebuildCore = m_RtPfExpectedStates[Drop - 1];
		m_RtPfRebuildFreeze = m_RtPfExpectedFreeze[Drop - 1];
		auto Trim = [](auto &v) { v.erase(v.begin(), v.begin() + Drop); };
		Trim(m_RtPfInputs);
		Trim(m_RtPfExpectedStates);
		Trim(m_RtPfExpectedFreeze);
		Trim(m_RtPfPath);
		std::erase_if(m_RtPfHookSegs, [](const RtPfHookSeg &Seg) { return Seg.tick < Drop; });
		for(auto &Seg : m_RtPfHookSegs)
			Seg.tick -= Drop;
		m_RtPfAnchorTick += Drop;
		m_RtPfPlayIdx -= Drop;
		m_RtPfLastInputIdx -= Drop;
		m_RtPfStartupInputs.clear();
		m_RtPfStartRoot = {};
		m_RtPfBufferChanged.notify_one();
	}
}

// Apply the current live-plan input. If its provisional prefix runs out,
// brake and let UpdateRtPathfinder anchor a fresh search at the live state.
bool CBotNet::ApplyRtPfRealInput(CNetObj_PlayerInput *pInput)
{
	if(!pInput || m_RtPfState != 1 || m_RtPfLocalID != GameClient()->m_Snap.m_LocalClientId ||
		!GameClient()->RequiresExactInputTicks())
		return false;
	CGameClient *pGame = GameClient();

	const int Tick = Client()->PredGameTick(g_Config.m_ClDummy);
	std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
	if(Tick == m_RtPfLastSentTick)
	{
		*pInput = m_RtPfLastSentInput;
		return true;
	}
	if(m_RtPfLastSentTick >= 0 && (int64_t)Tick != (int64_t)m_RtPfLastSentTick + 1)
	{
		m_RtPfReady = false;
		m_RtPfAnchorPosted = false;
		m_RtPfOutValid = false;
		m_RtPfFreshRootRequested.store(true, std::memory_order_relaxed);
	}

	// pull freshly generated ticks straight from the worker mailbox — the
	// UpdateRtPathfinder commit may not have run since the worker published
	// and the resume must not wait for it
	RtPfCommitSearchOutput();

	// Fire is an edge counter, not a held bit. Resetting it to zero can fire.
	const auto *pPrevious = reinterpret_cast<const CNetObj_PlayerInput *>(Client()->GetInput(Tick - 1, g_Config.m_ClDummy));
	if(pPrevious)
	{
		pInput->m_Fire = (pPrevious->m_Fire + (pPrevious->m_Fire & 1)) & 0x3f;
		pInput->m_NextWeapon = pPrevious->m_NextWeapon;
		pInput->m_PrevWeapon = pPrevious->m_PrevWeapon;
	}
	else
		pInput->m_Fire &= ~1;
	pInput->m_WantedWeapon = 0;
	pInput->m_PlayerFlags = PLAYERFLAG_PLAYING;

	int InputIdx = -1;
	if(m_RtPfReady)
	{
		InputIdx = Tick == m_RtPfLastInputTick ? m_RtPfLastInputIdx : m_RtPfPlayIdx;
		if(InputIdx < 0 || InputIdx >= (int)m_RtPfInputs.size() ||
			(Tick != m_RtPfLastInputTick && (int64_t)Tick != (int64_t)m_RtPfLastInputTick + 1) ||
			(int64_t)Tick != (int64_t)m_RtPfAnchorTick + InputIdx + 1 ||
			// A target-only rebuild leaves verified packets playable while
			// the worker switches roots. All hard resets close the Ready gate.
			(m_RtPfRebuildPending.load(std::memory_order_relaxed) && !m_RtPfAStar.PendingBaseWorld) ||
			m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
			m_RtPfFreshRootRequested.load(std::memory_order_relaxed))
		{
			InputIdx = -1;
			// Never replay the last command as an unbounded fallback: for
			// directional inputs this becomes a permanently held key. The
			// next main-thread update snapshots the current predicted state.
			m_RtPfReady = false;
			m_RtPfAnchorPosted = false;
			m_RtPfFreshRootRequested.store(true, std::memory_order_relaxed);
		}
	}
	// A one-tick open-tree branch is not enough to start: the next input
	// would immediately empty the buffer and cancel the search. Solved short
	// routes and an explicit tiny buffer still play without waiting.
	else if(m_RtPfAnchorPosted && m_RtPfPlayIdx < (int)m_RtPfInputs.size() &&
		((int)m_RtPfInputs.size() - m_RtPfPlayIdx >= (m_RtPfBufferLimit > 0 ? pf_min(3, m_RtPfBufferLimit) : 3) ||
			m_RtPfSearchDone.load(std::memory_order_relaxed)) &&
		!m_RtPfRebuildPending.load(std::memory_order_relaxed))
	{
		CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(m_RtPfLocalID);
		const bool RootMatches = pChar && (m_RtPfAnchorPosted && m_RtPfStartRoot.Epoch == m_RtPfEpoch &&
							  m_RtPfStartRoot.Offset == m_RtPfPlayIdx && m_RtPfStartRoot.Offset == (int)m_RtPfStartupInputs.size() &&
							  (int64_t)m_RtPfStartRoot.Tick == (int64_t)Tick - 1 &&
							  (int64_t)m_RtPfStartRoot.Tick == (int64_t)m_RtPfAnchorTick + m_RtPfPlayIdx &&
							  RtPfMatchesExactState(*pChar, m_RtPfStartRoot.State, m_RtPfStartRoot.Freeze));
		if(RootMatches && (int64_t)pGame->m_PredictedWorld.GameTick() == (int64_t)Tick - 1)
		{
			// The stamp follows the actual startup inputs at their original ticks.
			m_RtPfReady = true;
			m_RtPfAnchorPosted = false;
			InputIdx = m_RtPfPlayIdx;
		}
	}
	CNetObj_PlayerInput Expected = *pInput;
	if(InputIdx >= 0 && m_RtPfAStar.Run.UseWeapons)
	{
		const auto &Planned = m_RtPfInputs[InputIdx];
		if(Planned.m_WantedWeapon == WEAPON_GRENADE + 1 || Planned.m_WantedWeapon == WEAPON_SHOTGUN + 1 || Planned.m_WantedWeapon == WEAPON_GUN + 1 || Planned.m_WantedWeapon == WEAPON_LASER + 1)
			Expected.m_WantedWeapon = Planned.m_WantedWeapon;
		if(Planned.m_Fire & 1)
			Expected.m_Fire = pPrevious ? (pPrevious->m_Fire & 0x3f) | 1 : (Expected.m_Fire + 1) & 0x3f;
	}
	if(InputIdx >= 0 && !RtPfSameInputCounters(Expected, m_RtPfInputs[InputIdx]))
	{
		InputIdx = -1;
		m_RtPfReady = false;
		m_RtPfAnchorPosted = false;
		m_RtPfFreshRootRequested.store(true, std::memory_order_relaxed);
	}

	if(InputIdx >= 0)
	{
		const CNetObj_PlayerInput *pSrc = &m_RtPfInputs[InputIdx];
		if(Tick != m_RtPfLastInputTick)
		{
			m_RtPfPlayIdx = InputIdx + 1;
			if(m_RtPfFollowing)
				m_RtPfBufferChanged.notify_one();
		}
		m_RtPfLastInputTick = Tick;
		m_RtPfLastInputIdx = InputIdx;
		*pInput = *pSrc;
		m_RtPfLastSentTick = Tick;
		m_RtPfLastSentInput = *pInput;
		return true;
	}

	// braking while the worker (re)anchors — deterministic standstill
	pInput->m_Direction = 0;
	pInput->m_Jump = 0;
	pInput->m_Hook = 0;
	pInput->m_TargetX = 0;
	pInput->m_TargetY = -1; // aim up, avoid the (0,0) target
	if(!m_RtPfReady)
	{
		const int Brakes = (int)m_RtPfStartupInputs.size();
		if(m_RtPfAnchorPosted && (int64_t)Tick == (int64_t)m_RtPfAnchorTick + Brakes + 1)
		{
			// Cancel a provisional suffix atomically with recording the input
			// actually sent. It belongs to this absolute tick, not a later one.
			m_RtPfInputs.resize(Brakes);
			m_RtPfExpectedStates.resize(Brakes);
			m_RtPfExpectedFreeze.resize(Brakes);
			m_RtPfPath.resize(Brakes + 1);
			m_RtPfHookSegs.erase(std::remove_if(m_RtPfHookSegs.begin(), m_RtPfHookSegs.end(),
						     [Brakes](const RtPfHookSeg &Seg) { return Seg.tick >= Brakes; }),
				m_RtPfHookSegs.end());
			m_RtPfOutValid = false;
			m_RtPfOutTruncateTo = -1;
			m_RtPfOutInputs.clear();
			m_RtPfOutStates.clear();
			m_RtPfOutFreeze.clear();
			m_RtPfOutPath.clear();
			m_RtPfOutSegs.clear();
			m_RtPfPreviewPath.clear();
			m_RtPfOutRoot = {};
			m_RtPfStartRoot = {};
			m_RtPfStartupInputs.push_back(*pInput);
			m_RtPfInputs.push_back(*pInput);
			m_RtPfExpectedStates.push_back({});
			m_RtPfExpectedFreeze.push_back(0);
			m_RtPfPath.push_back(m_RtPfPath.back());
			m_RtPfPlayIdx = Brakes + 1;
			m_RtPfBufferChanged.notify_one();
			m_RtPfLastInputTick = Tick;
			m_RtPfLastInputIdx = Brakes;
		}
		else
			m_RtPfAnchorPosted = false;
		m_RtPfLastSentTick = Tick;
		m_RtPfLastSentInput = *pInput;
	}
	m_RtPfLastSentTick = Tick;
	m_RtPfLastSentInput = *pInput;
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
	// Project only the flow-field sources; the captured goals remain outside.
	for(const vec2 &fp : vSources)
	{
		const int tx = std::clamp((int)(fp.x / 32.0f), 0, m_MapWidth - 1);
		const int ty = std::clamp((int)(fp.y / 32.0f), 0, m_MapHeight - 1);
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

// RT add/remove methods live alongside PfEditTile in pathfinder_tab.cpp.

void CBotNet::RtPfClearForbiddenTiles()
{
	if(m_RtPfForbiddenTiles.empty())
		return;
	if(m_pRtForbiddenGrid)
		mem_zero(m_pRtForbiddenGrid, (size_t)m_MapWidth * m_MapHeight);
	m_RtPfForbiddenTiles.clear();
	RtPfAfterEditorChange();
}

void CBotNet::RtPfClearCustomFinishTiles()
{
	if(m_RtPfCustomFinishTiles.empty())
		return;
	if(m_pRtCustomFinishGrid)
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
	RtPfEnsureEditorGrids();
	if(!m_MapGridLoaded || !m_pRtForbiddenGrid || !m_pRtCustomFinishGrid)
		return;
	vec2 cam = pGame->m_Camera.m_Center;
	vec2 aim = cam + (pGame->m_Controls.m_aTargetPos[g_Config.m_ClDummy] - cam) * pGame->m_Camera.m_Zoom;
	int tx = (int)floorf(aim.x / 32.0f);
	int ty = (int)floorf(aim.y / 32.0f);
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
		else if(lmb && !rmb)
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
		if(tx >= -201 && ty >= -201 && tx <= m_MapWidth + 200 && ty <= m_MapHeight + 200 &&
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

	m_aPfWantBranches[1].store(g_Config.m_KxRtPfShowBranches != 0, std::memory_order_relaxed);
	// snapshot the plan (the worker mutates it concurrently)
	std::vector<vec2> vPath;
	std::vector<RtPfHookSeg> vSegs;
	bool ShowingPreview = false;
	int playIdx = 0;
	{
		std::lock_guard<std::mutex> lock(m_RtPfDataMutex);
		if(g_Config.m_KxRtPfShowPath)
		{
			ShowingPreview = m_RtPfPath.size() < 2 && m_RtPfPreviewPath.size() >= 2;
			vPath = ShowingPreview ? m_RtPfPreviewPath : m_RtPfPath;
		}
		if(g_Config.m_KxRtPfShowHooks)
			vSegs = m_RtPfHookSegs;
		playIdx = m_RtPfPlayIdx;
	}
	if(playIdx < 0 || ShowingPreview)
		playIdx = 0;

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
	if(g_Config.m_KxRtPfShowField && !m_RtPfFlowField)
		RtPfComputeFlowField();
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
				if(fdx_m >= 1e17f)
					fdx_m = fd;
				if(fdx_p >= 1e17f)
					fdx_p = fd;
				if(fdy_m >= 1e17f)
					fdy_m = fd;
				if(fdy_p >= 1e17f)
					fdy_p = fd;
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

	if(!m_RtPfRebuildPending.load() && !m_RtPfFreshRootRequested.load())
		RenderPfSearchPreview(PfGetSearchPreview(true), g_Config.m_KxRtPfShowBranches, g_Config.m_KxRtPfShowPath, ConfigAlpha, playIdx);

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
