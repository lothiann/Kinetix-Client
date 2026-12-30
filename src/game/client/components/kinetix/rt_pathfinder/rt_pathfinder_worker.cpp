#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>

#include <algorithm>
#include <chrono>
#include <thread>

// =========================================================
// REAL-TIME PATHFINDER — native Pathfinder search worker
// =========================================================
// The shared native search owns the frontier and complete world checkpoints.
// RT manages replanning roots and buffers search results for live playback.
// =========================================================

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

	auto &Run = m_RtPfAStar.Run;
	PfChunkResult Plan;
	bool PlanReady = false;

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
				Run.InfoRunId = m_RtPfInfoRunId;
				Run.TargetPoint = m_RtPfTargetPoint;
				Run.TargetValid = InitialMode != 0 && m_RtPfTargetValid;
				m_RtPfAStar.ExternalInputs = m_RtPfAStar.PendingIncrementalInputs;
				Run.pRtExternalInputs = &m_RtPfAStar.ExternalInputs;
				m_RtPfRebuildPending.store(false, std::memory_order_relaxed);
				Reanchor = true;
			}
		}
		if(Reanchor)
		{
			PlanReady = false;
			Plan = PfChunkResult{};
			{
				// Drop the previous root's search preview.
				std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
				m_RtPfPreviewPath.clear();
			}
			if(InitialMode != 0 && (!Run.TargetValid || distance(cur.Pos, Run.TargetPoint) <= Run.GoalRadius))
			{
				PfInfoFinish(true, Run.InfoRunId, PfInfoRetainedBytes(true), false);
				fnMarkSearchDone();
				continue;
			}
			Run.RootCore = cur;
			Run.RootFreeze = curFreeze;
			Run.RootJumpedTotal = cur.JumpedTotal;
			Run.SimStartTick = simTick;
			if(Run.Raceline)
				PfRunRacelineSearch(Run, Plan);
			else
				PfRunOrdinarySearch(Run, Plan);
			PfInfoFinish(true, Run.InfoRunId, PfInfoRetainedBytes(true) + PfInfoResultBytes(Plan),
				!Plan.traj.empty() && Plan.traj.size() == Plan.inputs.size() + 1);
			if(m_RtPfThreadCancel.load(std::memory_order_relaxed))
				break;
			if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
				continue; // a fresh root arrived while the search ran
			if(Plan.inputs.empty() || Plan.traj.size() != Plan.inputs.size() + 1 ||
				Plan.states.size() != Plan.inputs.size() || Plan.freezes.size() != Plan.inputs.size())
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

		RtPfPublishVerifiedPrefix(Run, Plan);
		{
			std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
			if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
				continue;
			const size_t BufferedEnd = m_RtPfOutValid && m_RtPfOutTruncateTo >= 0 ?
							   (size_t)m_RtPfOutTruncateTo + m_RtPfOutInputs.size() :
							   m_RtPfInputs.size();
			if(BufferedEnd >= Plan.inputs.size())
			{
				m_RtPfSearchDone.store(true, std::memory_order_relaxed);
				PlanReady = false;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	Run.pGridPathDistance = nullptr;
	m_RtPfThreadRunning.store(false);
	return;
}
