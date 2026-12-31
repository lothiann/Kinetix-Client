#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <thread>

// =========================================================
// REAL-TIME PATHFINDER — native Pathfinder search worker
// =========================================================
// The shared native search owns the frontier and complete world checkpoints.
// RT manages replanning roots and buffers search results for live playback.
// =========================================================

namespace
{
	// A point is a tracking objective, not a terminal tile. Continue from the
	// actual arrival world (including hook, projectiles and input counters).
	class CPointFollower
	{
		using Input = CNetObj_PlayerInput;
		const CBotNet::PfAStarRunContext &m_Run;
		std::unique_ptr<CGameWorld> m_pWorld, m_pTrial;

		bool Cancelled() const
		{
			return m_Run.pCancel->load(std::memory_order_relaxed) || m_Run.pRebuildPending->load(std::memory_order_relaxed) ||
			       m_Run.pOwner->m_RtPfFreshRootRequested.load(std::memory_order_relaxed);
		}

		bool Step(CGameWorld &World, const Input &Packet) const
		{
			auto *pTee = World.GetCharacterById(m_Run.LocalID);
			if(Cancelled() || !pTee || World.GameTick() >= INT_MAX - 1 ||
				(Packet.m_Hook && pTee->Core()->m_HookTick == INT_MAX) || (Packet.m_Jump && pTee->Core()->m_JumpedTotal == INT_MAX))
				return false;
			const auto &vOther = *m_Run.pRtExternalInputs;
			const int Tick = World.GameTick() + 1;
			auto Dispatch = [&](auto Method) {
				auto It = vOther.begin();
				auto Apply = [&]() {
					if(auto *pOther = World.GetCharacterById(It->ClientId))
						(pOther->*Method)(&It->Input);
					++It;
				};
				while(It != vOther.end() && It->Tick < 0 && It->ClientId < m_Run.LocalID)
					Apply();
				(pTee->*Method)(&Packet);
				while(It != vOther.end() && It->Tick < 0)
					Apply();
				It = std::lower_bound(It, vOther.end(), Tick, [](const auto &Entry, int T) { return Entry.Tick < T; });
				while(It != vOther.end() && It->Tick == Tick)
					Apply();
			};
			Dispatch(&CCharacter::OnDirectInput);
			++World.m_GameTick;
			Dispatch(&CCharacter::OnPredictedInput);
			World.Tick();
			return World.GetCharacterById(m_Run.LocalID) != nullptr;
		}

		bool Safe(CGameWorld &World) const
		{
			auto *pTee = World.GetCharacterById(m_Run.LocalID);
			const auto &Core = *pTee->Core();
			const auto Pos = pTee->m_Pos;
			const auto *pMap = World.Collision();
			if(Core.m_Pos != Pos || pTee->GameLayerClipped(Pos) || pTee->m_FreezeTime || Core.m_IsInFreeze || Core.m_DeepFrozen || Core.m_LiveFrozen ||
				PfLineTouchesForbidden(m_Run.pForbiddenGrid, m_Run.MapWidth, m_Run.MapHeight, pTee->m_PrevPos, Pos, &m_Run.vOutsideForbidden))
				return false;
			constexpr float D = CCharacterCore::PhysicalSize() / 3.f;
			for(float X : {-D, D})
				for(float Y : {-D, D})
				{
					const int I = pMap->GetPureMapIndex(Pos + vec2(X, Y));
					if(pMap->GetTileIndex(I) == TILE_DEATH || pMap->GetFrontTileIndex(I) == TILE_DEATH)
						return false;
				}
			for(int I : pMap->GetMapIndices(pTee->m_PrevPos, Pos))
			{
				if(pMap->IsCheckTeleport(I) || pMap->IsCheckEvilTeleport(I) || pMap->IsTeleport(I) || pMap->IsEvilTeleport(I))
					return false;
				for(int Tile : {pMap->GetTileIndex(I), pMap->GetFrontTileIndex(I)})
					if(Tile == TILE_FREEZE || Tile == TILE_DEATH || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE)
						return false;
			}
			return true;
		}

		void Record(PfChunkResult &Plan, const Input &Packet) const
		{
			auto *pTee = m_pWorld->GetCharacterById(m_Run.LocalID);
			const auto &Core = *pTee->Core();
			if(Core.m_HookState == HOOK_GRABBED && (Plan.states.empty() ? m_Run.RootCore.HookState : Plan.states.back().HookState) != HOOK_GRABBED)
			{
				Plan.hookTicks.push_back(int(Plan.inputs.size()));
				Plan.hookSegs.push_back({Core.m_Pos, Core.m_HookPos});
			}
			Plan.inputs.push_back(Packet);
			Plan.traj.push_back(Core.m_Pos);
			Plan.states.push_back({Core.m_Pos, Core.m_Vel, Core.m_HookPos, Core.m_HookDir, Core.m_HookState, Core.m_HookTick, Core.m_Jumped, Core.m_JumpedTotal});
			Plan.freezes.push_back(pTee->m_FreezeTime);
			Plan.freezeTicks += pTee->m_FreezeTime > 0;
			Plan.ticksSimulated = int(Plan.inputs.size());
			Plan.endFreezeTime = pTee->m_FreezeTime;
			Plan.endPos = Core.m_Pos;
			Plan.endVel = Core.m_Vel;
			Plan.endHookPos = Core.m_HookPos;
			Plan.endHookDir = Core.m_HookDir;
			Plan.endHookTick = Core.m_HookTick;
			Plan.endHookState = Core.m_HookState;
			Plan.endJumped = Core.m_Jumped;
			Plan.endJumpedTotal = Core.m_JumpedTotal;
		}

	public:
		explicit CPointFollower(const CBotNet::PfAStarRunContext &Run) : m_Run(Run) {}

		// The endpoint world stays at the same absolute tick. Only playback
		// indices and the verification stamp move with the main thread's window.
		static void Trim(CBotNet::PfAStarRunContext &Run, PfChunkResult &Plan, int Drop)
		{
			Run.SimStartTick += Drop;
			Run.RootCore = Plan.states[Drop - 1];
			Run.RootJumpedTotal = Run.RootCore.JumpedTotal;
			Run.RootFreeze = Plan.freezes[Drop - 1];
			Plan.freezeTicks -= (int)std::count_if(Plan.freezes.begin(), Plan.freezes.begin() + Drop, [](int T) { return T > 0; });
			Plan.ticksSimulated -= Drop;
			auto Erase = [Drop](auto &v) { v.erase(v.begin(), v.begin() + Drop); };
			Erase(Plan.inputs);
			Erase(Plan.states);
			Erase(Plan.freezes);
			Erase(Plan.traj);
			const auto First = std::lower_bound(Plan.hookTicks.begin(), Plan.hookTicks.end(), Drop);
			Plan.hookSegs.erase(Plan.hookSegs.begin(), Plan.hookSegs.begin() + (First - Plan.hookTicks.begin()));
			Plan.hookTicks.erase(Plan.hookTicks.begin(), First);
			for(auto &Tick : Plan.hookTicks)
				Tick -= Drop;
		}

		bool Start(PfChunkResult &Plan, const std::vector<Input> &vCommitted)
		{
			m_pWorld = std::make_unique<CGameWorld>();
			m_pTrial = std::make_unique<CGameWorld>();
			if(!m_pWorld->CopyWorldForSimulation(*m_Run.pBaseWorld))
				return false;
			m_pWorld->m_WorldConfig.m_PredictEvents = false;
			m_pWorld->m_PredictedEvents.clear();
			if(Plan.traj.empty())
				Plan.traj.push_back(m_Run.RootCore.Pos);
			for(size_t i = 0; i < Plan.inputs.size(); ++i)
			{
				if(!Step(*m_pWorld, Plan.inputs[i]))
					return false;
				auto *pTee = m_pWorld->GetCharacterById(m_Run.LocalID);
				if(pTee->m_Pos != Plan.traj[i + 1] || pTee->Core()->m_Vel != Plan.states[i].Vel || pTee->m_FreezeTime != Plan.freezes[i])
					return false;
			}
			for(const auto &Packet : vCommitted)
			{
				if(!Step(*m_pWorld, Packet) || !Safe(*m_pWorld))
					return false;
				Record(Plan, Packet);
			}
			Plan.reachedFinish = false;
			return true;
		}

		// Try braking before a fast crossing. Never sacrifice the solver's
		// verified arrival if the alternative misses the point or a hazard.
		bool Approach(PfChunkResult &Plan, size_t Protected)
		{
			if(Plan.inputs.size() < 8 || length(Plan.endVel) <= 8.f)
				return false;
			const size_t Begin = std::max(Protected, Plan.inputs.size() - 6);
			if(Begin >= Plan.inputs.size())
				return false;
			PfChunkResult Trial;
			if(!Start(Trial, {Plan.inputs.begin(), Plan.inputs.begin() + Begin}))
				return false;
			for(int I = 0; I < 16 && Advance(Trial); ++I)
				if(distance(Trial.endPos, m_Run.TargetPoint) <= m_Run.GoalRadius)
				{
					Plan = std::move(Trial);
					return true;
				}
			return false;
		}

		// Receding horizon: compare complete native flights, then commit just
		// their first command. A successful command never terminates tracking.
		bool Advance(PfChunkResult &Plan)
		{
			auto *pTee = m_pWorld->GetCharacterById(m_Run.LocalID);
			const auto &Core = *pTee->Core();
			const auto &Last = pTee->GetLatestInput();
			Input Base{};
			Base.m_PlayerFlags = PLAYERFLAG_PLAYING;
			Base.m_Fire = (Last.m_Fire + (Last.m_Fire & 1)) & 63;
			Base.m_NextWeapon = Last.m_NextWeapon;
			Base.m_PrevWeapon = Last.m_PrevWeapon;
			Base.m_TargetY = -1;
			Input Best{};
			constexpr int Horizon = 7;
			int Longest = 0;
			float BestCost = 1.e30f;
			auto Try = [&](Input Action) {
				if(Cancelled() || !m_pTrial->RestoreWorldForSimulation(*m_pWorld))
					return;
				const Input First = Action;
				float Cost = 0;
				int N = 0;
				for(; N < Horizon; ++N)
				{
					if(!Step(*m_pTrial, Action) || !Safe(*m_pTrial))
						break;
					const auto &Next = *m_pTrial->GetCharacterById(m_Run.LocalID)->Core();
					const vec2 Delta = Next.m_Pos - m_Run.TargetPoint;
					const float Gap = length(Delta);
					Cost += Gap + 2.f * std::max(0.f, Gap - m_Run.GoalRadius) + 1.5f * length(Next.m_Vel) + std::max(0.f, Delta.y);
					// Account for releasing a hook after a short impulse, not
					// only a full horizon of pulling in the same direction.
					if(Action.m_Hook && Next.m_HookState == HOOK_GRABBED)
					{
						const vec2 Want = -Delta / 6.f - Next.m_Vel - vec2(0, 1.5f);
						if(dot(Want, Next.m_HookPos - Next.m_Pos) <= 0.f)
							Action.m_Hook = 0;
					}
					const float Steer = -Delta.x / 5.f - Next.m_Vel.x;
					Action.m_Direction = (Steer > 0.75f) - (Steer < -0.75f);
				}
				if(N > Longest || (N == Longest && Cost < BestCost))
				{
					Best = First;
					Longest = N;
					BestCost = Cost;
				}
			};
			Try(Base);
			if(BestCost > 0.f || Longest != Horizon)
			{
				for(int D : {0, -1, 1})
				{
					Input Action = Base;
					Action.m_Direction = D;
					if(D)
						Try(Action);
					if(!(Core.m_Jumped & 3))
					{
						Action.m_Jump = 1;
						Try(Action);
						Action.m_Jump = 0;
					}
					Action.m_Hook = 1;
					if(Core.m_HookState == HOOK_GRABBED || Core.m_HookState == HOOK_FLYING)
					{
						Action.m_TargetX = Last.m_TargetX;
						Action.m_TargetY = Last.m_TargetY;
						Try(Action);
					}
					else if(Core.m_HookState == HOOK_IDLE)
					{
						for(int Ray = 0; Ray < 16; ++Ray)
						{
							const vec2 Dir = direction(Ray * (pi / 8.f));
							Action.m_TargetX = round_to_int(Dir.x * 1000);
							Action.m_TargetY = round_to_int(Dir.y * 1000);
							Try(Action);
						}
					}
				}
			}
			if(!Longest || !Step(*m_pWorld, Best) || !Safe(*m_pWorld))
				return false;
			Record(Plan, Best);
			return true;
		}
	};
} // namespace

void CBotNet::RtPfThreadWorker()
{
	CGameWorld *pBaseWorld = m_RtPfAStar.BaseWorld.get();
	int LocalID = m_RtPfLocalID;
	if(!pBaseWorld || LocalID < 0)
	{
		PfInfoFinish(true, m_RtPfAStar.Run.InfoRunId, PfInfoRetainedBytes(true), false);
		m_RtPfThreadRunning.store(false);
		return;
	}

	CCollision *pColl = pBaseWorld->Collision();
	if(!pColl)
	{
		dbg_msg("rtpathfinder", "worker: no collision in sim world");
		PfInfoFinish(true, m_RtPfAStar.Run.InfoRunId, PfInfoRetainedBytes(true), false);
		m_RtPfThreadRunning.store(false);
		return;
	}

	const std::vector<vec2> *pFinishes = &m_RtPfAStar.GoalTiles;
	if(pFinishes->empty() && m_RtPfRunMode == 0)
	{
		dbg_msg("rtpathfinder", "worker: no finish tiles");
		PfInfoFinish(true, m_RtPfAStar.Run.InfoRunId, PfInfoRetainedBytes(true), false);
		m_RtPfThreadRunning.store(false);
		return;
	}

	const int InitialMode = m_RtPfRunMode;
	PfAState cur{};
	int curFreeze = 0;
	int simTick = pBaseWorld->GameTick();

	// Keep the configured commit distance immutable on the main thread.
	// Blitz follows only the required journal; Raceline already seeds its
	// frontier from the complete retained buffer.
	auto Run = m_RtPfAStar.Run;
	const int CommitTicks = Run.RtCommitTicks;
	uint64_t Epoch = 0;
	PfChunkResult Plan;
	bool PlanReady = false;
	std::unique_ptr<CPointFollower> pFollower;

	auto fnMarkSearchDone = [&]() {
		std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
		if(Epoch == m_RtPfEpoch && !m_RtPfRebuildPending.load(std::memory_order_relaxed))
			m_RtPfSearchDone.store(true, std::memory_order_relaxed);
	};
	while(!m_RtPfThreadCancel.load(std::memory_order_relaxed))
	{
		bool Reanchor = false;
		bool GoalInPrefix = false;
		std::vector<CNetObj_PlayerInput> vCommitted;
		{
			std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
			if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
			{
				if(m_RtPfAStar.PendingBaseWorld)
				{
					m_RtPfAStar.SimWorld.reset();
					Run.pSimWorld = nullptr;
					m_RtPfAStar.BaseWorld = std::move(m_RtPfAStar.PendingBaseWorld);
					Run.pBaseWorld = m_RtPfAStar.BaseWorld.get();
				}
				cur = m_RtPfRebuildCore;
				curFreeze = m_RtPfRebuildFreeze;
				simTick = m_RtPfAnchorTick;
				Epoch = m_RtPfEpoch;
				Run.InfoRunId = m_RtPfInfoRunId;
				Run.TargetPoint = m_RtPfTargetPoint;
				Run.TargetValid = InitialMode != 0 && m_RtPfTargetValid;
				Run.RtCommitTicks = CommitTicks;
				if(!Run.Raceline && Run.TargetValid && m_RtPfReady)
					Run.RtCommitTicks = std::max(CommitTicks, (int)m_RtPfInputs.size() - m_RtPfPlayIdx);
				// If the retained path already crosses the point, resume from
				// its last input instead of terminating at the first crossing.
				if(Run.TargetValid)
				{
					GoalInPrefix = distance(cur.Pos, Run.TargetPoint) <= Run.GoalRadius || std::any_of(m_RtPfPath.begin(), m_RtPfPath.end(), [&](vec2 Pos) {
						return distance(Pos, Run.TargetPoint) <= Run.GoalRadius;
					});
					if(GoalInPrefix)
						vCommitted = m_RtPfReady ? m_RtPfInputs : m_RtPfStartupInputs;
				}
				m_RtPfAStar.ExternalInputs = m_RtPfAStar.PendingIncrementalInputs;
				Run.pRtExternalInputs = &m_RtPfAStar.ExternalInputs;
				m_RtPfRebuildPending.store(false, std::memory_order_relaxed);
				Reanchor = true;
			}
		}
		if(Reanchor)
		{
			pFollower.reset();
			PlanReady = false;
			Plan = PfChunkResult{};
			{
				// Drop the previous root's search preview.
				std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
				m_RtPfPreviewPath.clear();
			}
			if(InitialMode != 0 && !Run.TargetValid)
			{
				PfInfoFinish(true, Run.InfoRunId, PfInfoRetainedBytes(true), false);
				fnMarkSearchDone();
				continue;
			}
			Run.RootCore = cur;
			Run.RootFreeze = curFreeze;
			Run.RootJumpedTotal = cur.JumpedTotal;
			Run.SimStartTick = simTick;
			if(!GoalInPrefix)
			{
				if(Run.Raceline)
					PfRunRacelineSearch(Run, Plan);
				else
					PfRunOrdinarySearch(Run, Plan);
			}
			if(m_RtPfThreadCancel.load(std::memory_order_relaxed))
				break;
			if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
				continue; // a fresh root arrived while the search ran
			const bool Valid = !Plan.inputs.empty() && Plan.traj.size() == Plan.inputs.size() + 1 &&
					   Plan.states.size() == Plan.inputs.size() && Plan.freezes.size() == Plan.inputs.size();
			if(Run.TargetValid && (GoalInPrefix || (Valid && Plan.reachedFinish)))
			{
				size_t Protected;
				{
					std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
					Protected = m_RtPfReady ? std::min(m_RtPfInputs.size(), (size_t)m_RtPfPlayIdx + std::max(0, CommitTicks)) : m_RtPfStartupInputs.size();
				}
				pFollower = std::make_unique<CPointFollower>(Run);
				if((GoalInPrefix || !pFollower->Approach(Plan, Protected)) && !pFollower->Start(Plan, vCommitted))
					pFollower.reset();
			}
			if(!pFollower)
				PfInfoFinish(true, Run.InfoRunId, PfInfoRetainedBytes(true) + PfInfoResultBytes(Plan), Valid);
			if(!Valid && !pFollower)
			{
				fnMarkSearchDone();
				dbg_msg("rtpathfinder", "native RT search found no replayable route from the current root");
				continue;
			}
			PlanReady = true;
		}

		if(!PlanReady)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
			continue;
		}

		if(pFollower)
		{
			const int Ahead = Run.LiveBufferLimit > 0 ? Run.LiveBufferLimit : 32;
			int Played, Drop;
			bool Resync = false;
			{
				std::unique_lock<std::mutex> Lock(m_RtPfDataMutex);
				if(Epoch != m_RtPfEpoch || m_RtPfRebuildPending.load(std::memory_order_relaxed))
					continue;
				if(m_RtPfFreshRootRequested.load(std::memory_order_relaxed))
				{
					PlanReady = false;
					continue;
				}
				Played = m_RtPfPlayIdx;
				Drop = m_RtPfAnchorTick - Run.SimStartTick;
				const size_t Keep = m_RtPfReady ? std::min(m_RtPfInputs.size(), (size_t)Played + std::max(0, CommitTicks)) : m_RtPfStartupInputs.size();
				const auto &vRequired = m_RtPfReady ? m_RtPfInputs : m_RtPfStartupInputs;
				const int64_t Buffered = m_RtPfOutValid ? (int64_t)m_RtPfOutTruncateTo + (int64_t)m_RtPfOutInputs.size() : (int64_t)m_RtPfInputs.size();
				if(Drop < 0 || (size_t)Drop > Plan.inputs.size() || (!m_RtPfReady && (!m_RtPfAnchorPosted || Keep != (size_t)Played)))
				{
					m_RtPfFreshRootRequested.store(true, std::memory_order_relaxed);
					PlanReady = false;
					continue;
				}
				// Startup brakes and the commit fence can grow during approach.
				// Replay the actual packets, never shift an old plan in time.
				Resync = Keep > Plan.inputs.size() - Drop || (Keep && mem_comp(vRequired.data(), Plan.inputs.data() + Drop, Keep * sizeof(CNetObj_PlayerInput)));
				if(Resync)
					vCommitted.assign(vRequired.begin(), vRequired.begin() + Keep);
				else if(!Drop && m_RtPfFollowing && (int64_t)Plan.inputs.size() >= (int64_t)Played + Ahead && Buffered >= (int64_t)Played + Ahead)
				{
					m_RtPfBufferChanged.wait_for(Lock, std::chrono::milliseconds(20));
					continue;
				}
				m_RtPfFollowing = true;
			}
			if(Drop)
				CPointFollower::Trim(Run, Plan, Drop);
			if(Resync)
			{
				Plan = {};
				if(Run.SimStartTick != simTick || !pFollower->Start(Plan, vCommitted))
				{
					fnMarkSearchDone();
					PlanReady = false;
					continue;
				}
			}
			// Fill a rolling lookahead, not a finite post-arrival tail. Each
			// consumed command makes room for another native decision.
			if(int64_t(Plan.inputs.size()) < int64_t(Played) + Ahead && !pFollower->Advance(Plan))
				pFollower.reset();
		}
		RtPfPublishVerifiedPrefix(Run, Plan);
		{
			std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
			if(Epoch != m_RtPfEpoch || m_RtPfRebuildPending.load(std::memory_order_relaxed))
				continue;
			if(pFollower && (int64_t)Plan.inputs.size() < (int64_t)m_RtPfPlayIdx + (Run.LiveBufferLimit > 0 ? Run.LiveBufferLimit : 32))
				continue;
			const size_t BufferedEnd = m_RtPfOutValid && m_RtPfOutTruncateTo >= 0 ?
							   (size_t)m_RtPfOutTruncateTo + m_RtPfOutInputs.size() :
							   m_RtPfInputs.size();
			if(!pFollower && BufferedEnd >= Plan.inputs.size())
			{
				m_RtPfSearchDone.store(true, std::memory_order_relaxed);
				PlanReady = false;
			}
		}
		if(!pFollower)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	Run.pGridPathDistance = nullptr;
	m_RtPfThreadRunning.store(false);
	return;
}
