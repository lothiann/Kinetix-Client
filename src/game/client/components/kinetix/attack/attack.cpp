#include "helpers.h"

#include <engine/client.h>
#include <engine/shared/config.h>

#include <game/client/components/kinetix/kinetix.h>
#include <game/client/gameclient.h>
#include <game/client/prediction/gameworld.h>
#include <game/collision.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

namespace
{
	constexpr int HELPERS_COUNTER_MASK = 0x3f;

	bool HelpersSameInput(const CNetObj_PlayerInput &A, const CNetObj_PlayerInput &B)
	{
		return A.m_Direction == B.m_Direction && A.m_TargetX == B.m_TargetX && A.m_TargetY == B.m_TargetY &&
		       A.m_Jump == B.m_Jump && A.m_Fire == B.m_Fire && A.m_Hook == B.m_Hook &&
		       A.m_PlayerFlags == B.m_PlayerFlags && A.m_WantedWeapon == B.m_WantedWeapon &&
		       A.m_NextWeapon == B.m_NextWeapon && A.m_PrevWeapon == B.m_PrevWeapon;
	}

	bool HelpersSameCounters(const CNetObj_PlayerInput &A, const CNetObj_PlayerInput &B)
	{
		return (A.m_Fire & HELPERS_COUNTER_MASK) == (B.m_Fire & HELPERS_COUNTER_MASK) &&
		       (A.m_NextWeapon & HELPERS_COUNTER_MASK) == (B.m_NextWeapon & HELPERS_COUNTER_MASK) &&
		       (A.m_PrevWeapon & HELPERS_COUNTER_MASK) == (B.m_PrevWeapon & HELPERS_COUNTER_MASK);
	}

	CNetObj_PlayerInput HelpersReleaseInput(const CNetObj_PlayerInput &Previous)
	{
		CNetObj_PlayerInput Input{};
		// A counter reset can synthesize presses. Only advance an odd fire
		// counter to its release; keep both weapon counters at their last value.
		Input.m_Fire = ((Previous.m_Fire & HELPERS_COUNTER_MASK) + (Previous.m_Fire & 1)) & HELPERS_COUNTER_MASK;
		Input.m_NextWeapon = Previous.m_NextWeapon & HELPERS_COUNTER_MASK;
		Input.m_PrevWeapon = Previous.m_PrevWeapon & HELPERS_COUNTER_MASK;
		Input.m_TargetX = Previous.m_TargetX;
		Input.m_TargetY = Previous.m_TargetY;
		if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
			Input.m_TargetY = -1;
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		return Input;
	}

	bool HelpersTasOwnsInput(const CGameClient &Game)
	{
		return Game.m_Tas.IsJoined() || Game.m_Tas.IsRealPlaying() || Game.m_Tas.IsPreparing();
	}

	bool HelpersOnline(CGameClient &Game)
	{
		return Game.Client() && Game.Client()->State() == IClient::STATE_ONLINE;
	}

	bool HelpersConnected(CGameClient &Game, int Dummy)
	{
		return Game.Client() && Dummy >= 0 && Dummy < MAX_DUMMIES && (Dummy == 0 || Game.Client()->DummyConnected(Dummy)) &&
		       Game.m_aLocalIds[Dummy] >= 0 && Game.m_aLocalIds[Dummy] < MAX_CLIENTS;
	}

	bool HelpersOtherOwner(CBotNet &Bot, CGameClient &Game, int Dummy)
	{
		if(Dummy == g_Config.m_ClDummy || HelpersTasOwnsInput(Game))
			return true;
		const CBotNetDummy &State = Bot.m_aDummies[Dummy];
		if(State.m_MacroPlaying || State.m_MacroRecording || State.m_PathfinderGoActive)
			return true;
		if(g_Config.m_ClDummyCopyMoves && (!g_Config.m_KxSmartCopyMoves || Bot.m_aSmartCopyAllow[Dummy]))
			return true;
		const int CopyId = g_Config.m_KxCopyTargetId;
		if(g_Config.m_KxCopyMoves && CopyId >= 0 && CopyId < MAX_CLIENTS &&
			Game.m_aClients[CopyId].m_Active && Game.m_Snap.m_aCharacters[CopyId].m_Active)
			return true;
		// ProcessDummy records whether Aled actually supplied this slot's input.
		return g_Config.m_KxAledEnabled && g_Config.m_KxAledUseDummies != 0 && State.m_AledOwnsInput;
	}

	bool HelpersEligible(CBotNet &Bot, CGameClient &Game, int Dummy)
	{
		if(!g_Config.m_KxHelpers || !HelpersConnected(Game, Dummy) || !Bot.IsHelpersDummy(Dummy) ||
			HelpersOtherOwner(Bot, Game, Dummy))
			return false;
		const int ActorId = Game.m_aLocalIds[Dummy];
		return Game.m_aClients[ActorId].m_Active && Game.m_PredictedWorld.GetCharacterById(ActorId);
	}

	struct CHelpersSettings
	{
		int m_Main = -1;
		int m_RescueRadius = 0;
		int m_TargetDistance = 0;
		int m_MainDistance = 0;
		int m_FireDistance = 0;
		int m_HookDistance = 0;
		int m_StandDistance = 0;
		int m_MainStandDistance = 0;
		bool m_Rescue = false;
		bool m_RescueAll = false;
		bool m_TargetAll = false;
		std::array<bool, MAX_CLIENTS> m_aTargets{};
		std::array<bool, MAX_CLIENTS> m_aBots{};
		std::array<bool, MAX_CLIENTS> m_aRescue{};

		bool operator==(const CHelpersSettings &) const = default;
	};

	CHelpersSettings HelpersSettings(CBotNet &Bot)
	{
		CHelpersSettings Settings;
		Settings.m_Main = g_Config.m_KxMain;
		Settings.m_RescueRadius = g_Config.m_KxRescueRadius;
		Settings.m_TargetDistance = g_Config.m_KxTargetDist;
		Settings.m_MainDistance = g_Config.m_KxMainDist;
		Settings.m_FireDistance = g_Config.m_KxFireDist;
		Settings.m_HookDistance = g_Config.m_KxHookDist;
		Settings.m_StandDistance = g_Config.m_KxStandDist;
		Settings.m_MainStandDistance = g_Config.m_KxMainStandDist;
		Settings.m_Rescue = g_Config.m_KxRescue != 0;
		Settings.m_RescueAll = g_Config.m_KxRescueAll != 0;
		Settings.m_TargetAll = g_Config.m_KxTargetAll != 0;
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			Settings.m_aTargets[Id] = Bot.m_TargetList[Id];
			Settings.m_aBots[Id] = Bot.m_BotsList[Id];
			Settings.m_aRescue[Id] = Bot.m_RescueList[Id];
		}
		return Settings;
	}

	bool HelpersFrozen(const CCharacter &Character)
	{
		return Character.m_FreezeTime != 0 || Character.Core()->m_DeepFrozen || Character.Core()->m_LiveFrozen;
	}

	bool HelpersCanInteract(CCharacter &Actor, CCharacter &Target)
	{
		const CCharacterCore &A = *Actor.Core();
		const CCharacterCore &T = *Target.Core();
		if(!(A.m_Super || T.m_Super) && (A.m_Solo || T.m_Solo || !Actor.CanCollide(Target.GetCid())))
			return false;
		const bool CanHook = !A.m_HookHitDisabled && A.m_Tuning.m_PlayerHooking != 0;
		const bool CanHammer = !Actor.HammerHitDisabled() && Actor.GetWeaponGot(WEAPON_HAMMER);
		return CanHook || CanHammer;
	}

	struct CHelpersTarget
	{
		int m_Id = -1;
		EHelpersTask m_Task = EHelpersTask::IDLE;
	};

	CHelpersTarget HelpersSelectTarget(CGameClient &Game, int ActorId, const CHelpersSettings &Settings)
	{
		CGameWorld &World = Game.m_PredictedWorld;
		CCharacter *pActor = World.GetCharacterById(ActorId);
		if(!pActor)
			return {};
		const vec2 Pos = pActor->Core()->m_Pos;
		int RescueId = -1;
		int ExplicitId = -1;
		int RegularId = -1;
		float RescueDistance = std::numeric_limits<float>::max();
		float ExplicitDistance = std::numeric_limits<float>::max();
		float RegularDistance = Settings.m_TargetDistance > 0 ? Settings.m_TargetDistance : std::numeric_limits<float>::max();
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			CCharacter *pTarget = World.GetCharacterById(Id);
			if(Id == ActorId || !Game.m_aClients[Id].m_Active || !pTarget || !HelpersCanInteract(*pActor, *pTarget))
				continue;
			const bool ExplicitEnemy = !Settings.m_TargetAll && Settings.m_aTargets[Id];
			const bool Frozen = HelpersFrozen(*pTarget);
			const float Distance = distance(Pos, pTarget->Core()->m_Pos);
			if(Settings.m_Rescue && Frozen && !ExplicitEnemy)
			{
				const bool Ally = Id == Settings.m_Main || Settings.m_aBots[Id] ||
						  (Settings.m_RescueAll ? !Settings.m_aRescue[Id] : Settings.m_aRescue[Id]);
				const bool InRadius = Settings.m_RescueRadius <= 0 || Id == Settings.m_Main || Distance < Settings.m_RescueRadius;
				if(Ally && InRadius && Distance < RescueDistance)
				{
					RescueId = Id;
					RescueDistance = Distance;
				}
			}
			if(ExplicitEnemy)
			{
				if(Distance < ExplicitDistance)
				{
					ExplicitId = Id;
					ExplicitDistance = Distance;
				}
			}
			else if(Settings.m_TargetAll && !Settings.m_aTargets[Id] && !Settings.m_aBots[Id] &&
				Id != Settings.m_Main && !Frozen && Distance < RegularDistance &&
				World.Collision()->IntersectLine(Pos, pTarget->Core()->m_Pos, nullptr, nullptr) == 0)
			{
				RegularId = Id;
				RegularDistance = Distance;
			}
		}
		if(RescueId >= 0)
			return {RescueId, EHelpersTask::RESCUE};
		if(ExplicitId >= 0)
			return {ExplicitId, EHelpersTask::ATTACK};
		if(RegularId >= 0)
			return {RegularId, EHelpersTask::ATTACK};
		const int Main = Settings.m_Main;
		if(Main >= 0 && Main < MAX_CLIENTS && Main != ActorId && Game.m_aClients[Main].m_Active)
			if(CCharacter *pMain = World.GetCharacterById(Main))
				if(distance(Pos, pMain->Core()->m_Pos) <= Settings.m_MainDistance)
					return {Main, EHelpersTask::ESCORT};
		return {};
	}

	bool HelpersEscortStanding(CGameClient &Game, int ActorId, const CHelpersTarget &Target, const CHelpersSettings &Settings)
	{
		if(Target.m_Task != EHelpersTask::ESCORT)
			return false;
		const CCharacter *pActor = Game.m_PredictedWorld.GetCharacterById(ActorId);
		const CCharacter *pMain = Game.m_PredictedWorld.GetCharacterById(Target.m_Id);
		return pActor && pMain && distance(pActor->Core()->m_Pos, pMain->Core()->m_Pos) <= Settings.m_MainStandDistance;
	}

	std::vector<CHelpersExternalInput> HelpersExternalInputs(CGameClient &Game, int ActorId, int RootTick, int MaxTicks)
	{
		std::array<int, MAX_CLIENTS> aSlots;
		aSlots.fill(-1);
		for(int Dummy = 0; Dummy < MAX_DUMMIES; ++Dummy)
			if(HelpersConnected(Game, Dummy))
				aSlots[Game.m_aLocalIds[Dummy]] = Dummy;
		std::vector<CHelpersExternalInput> vInputs;
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			CCharacter *pCharacter = Game.m_PredictedWorld.GetCharacterById(Id);
			if(Id == ActorId || !pCharacter)
				continue;
			if(aSlots[Id] >= 0)
			{
				if(aSlots[Id] != g_Config.m_ClDummy && !Game.PredictDummy())
					continue;
				// The completed root already consumed this absolute tick. Held
				// local inputs come from its connection's real input history.
				CNetObj_PlayerInput Input = pCharacter->GetLatestInput();
				if(const int *pInput = Game.Client()->GetInput(Game.m_PredictedWorld.GameTick(), aSlots[Id]))
					Input = *reinterpret_cast<const CNetObj_PlayerInput *>(pInput);
				vInputs.push_back({Id, Input, -1});
			}
			else if(g_Config.m_ClAntiPingPreInput)
			{
				// OnPredict only dispatches a remote input at its actual intended
				// tick. Otherwise the native character keeps its stored input; in
				// particular its direct-input history must not advance artificially.
				for(int64_t Tick = (int64_t)RootTick + 1;
					Tick <= (int64_t)RootTick + MaxTicks && Tick <= std::numeric_limits<int>::max(); ++Tick)
				{
					if(Tick < 0)
						continue;
					const auto &PreInput = Game.m_aClients[Id].m_aPreInputs[Tick % 200];
					if(PreInput.m_IntendedTick != Tick)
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
					vInputs.push_back({Id, Input, (int)Tick});
				}
			}
		}
		return vInputs;
	}

	bool HelpersSameExternal(const std::vector<CHelpersExternalInput> &A, const std::vector<CHelpersExternalInput> &B, int CompletedTick)
	{
		size_t Left = 0;
		size_t Right = 0;
		for(;;)
		{
			while(Left < A.size() && A[Left].m_Tick >= 0 && A[Left].m_Tick <= CompletedTick)
				++Left;
			while(Right < B.size() && B[Right].m_Tick >= 0 && B[Right].m_Tick <= CompletedTick)
				++Right;
			if(Left == A.size() || Right == B.size())
				return Left == A.size() && Right == B.size();
			if(A[Left].m_ClientId != B[Right].m_ClientId || A[Left].m_Tick != B[Right].m_Tick ||
				!HelpersSameInput(A[Left].m_Input, B[Right].m_Input))
				return false;
			++Left;
			++Right;
		}
	}

	struct CHelpersContext
	{
		const CCollision *m_pCollision = nullptr;
		CGameWorld::SPredictionConfig m_PredictionConfig;
		std::vector<int> m_vValues;

		bool operator==(const CHelpersContext &) const = default;
	};

	CHelpersContext HelpersContext(CGameClient &Game)
	{
		CGameWorld &World = Game.m_PredictedWorld;
		const auto &Config = World.m_WorldConfig;
		CHelpersContext Context;
		Context.m_pCollision = World.Collision();
		Context.m_PredictionConfig = World.PredictionConfig();
		Context.m_vValues = {g_Config.m_ClDummy, World.m_LocalClientId, Game.PredictDummy(), g_Config.m_ClAntiPingPreInput,
			Config.m_IsDDRace, Config.m_IsVanilla, Config.m_IsFNG, Config.m_InfiniteAmmo,
			Config.m_PredictTiles, Config.m_PredictFreeze, Config.m_PredictWeapons, Config.m_PredictDDRace,
			Config.m_IsSolo, Config.m_UseTuneZones, Config.m_BugDDRaceInput, Config.m_NoWeakHookAndBounce,
			Config.m_PredictTeleports, Config.m_OldLaser, Config.m_KxAfNoDeathContact,
			World.m_Teams.m_NumDDRaceTeams, g_Config.m_SvOldTeleportHook, g_Config.m_SvOldTeleportWeapons};
		for(int Dummy = 0; Dummy < MAX_DUMMIES; ++Dummy)
			Context.m_vValues.push_back(HelpersConnected(Game, Dummy) ? Game.m_aLocalIds[Dummy] : -1);
		for(int Id = 0; Id < MAX_CLIENTS; ++Id)
		{
			CCharacter *pCharacter = World.GetCharacterById(Id);
			Context.m_vValues.insert(Context.m_vValues.end(), {pCharacter != nullptr, World.m_Teams.Team(Id), World.m_Teams.GetSolo(Id)});
			if(pCharacter)
			{
				const CCharacterCore &Core = *pCharacter->Core();
				Context.m_vValues.insert(Context.m_vValues.end(), {pCharacter->m_IsLocal, pCharacter->m_GameTeam,
											  Core.m_Solo, Core.m_Super, Core.m_Invincible, Core.m_CollisionDisabled, Core.m_HookHitDisabled,
											  Core.m_HammerHitDisabled, Core.m_Jumps, Core.m_EndlessHook, Core.m_EndlessJump});
			}
		}
		for(int Zone = 0; Zone < TuneZone::NUM; ++Zone)
		{
			const int *pTuning = World.TuningList()[Zone].NetworkArray();
			Context.m_vValues.insert(Context.m_vValues.end(), pTuning, pTuning + CTuningParams::Num());
		}
		return Context;
	}

	bool HelpersMatchesSample(const CHelpersSample &Sample, const CGameWorld &World, int ActorId, int TargetId)
	{
		return Sample.m_Actor.Matches(World, ActorId) && (TargetId < 0 || Sample.m_Target.Matches(World, TargetId));
	}
} // namespace

struct CHelpersController::CImpl
{
	struct CRoot
	{
		uint64_t m_Epoch = 0;
		int m_Dummy = -1;
		int m_Tick = -1;
		CHelpersSettings m_Settings;
		std::shared_ptr<const CHelpersContext> m_pContext;
		CHelpersRequest m_Request;
		CNetObj_PlayerInput m_RootInput{};
		std::atomic<bool> m_Cancel{false};
		// Only these mailbox/journal fields cross threads, under m_Mutex.
		std::vector<CNetObj_PlayerInput> m_vSentInputs;
		bool m_Queued = true;
		bool m_Done = false;
		bool m_HasOutput = false;
		bool m_Succeeded = false;
		CHelpersResult m_Output;
	};

	struct CSlot
	{
		std::shared_ptr<CRoot> m_pRoot;
		CHelpersResult m_Plan;
		bool m_HasPlan = false;
		bool m_RenderOwned = false;
		bool m_OwnedInput = false;
		bool m_ReleasePending = false;
		int m_ActorId = -1;
		int m_LastSentTick = -1;
		int m_LastSentActorId = -1;
		CNetObj_PlayerInput m_LastSentInput{};
		std::vector<std::pair<int, CNetObj_PlayerInput>> m_vSentHistory;
		int m_ObservedTick = -1;
		CHelpersSample m_Observed;
	};

	std::mutex m_Mutex;
	std::condition_variable m_Condition;
	std::thread m_Worker;
	bool m_Stopping = true;
	int m_NextSlot = 0;
	uint64_t m_NextEpoch = 0;
	std::array<CSlot, MAX_DUMMIES> m_aSlots;
	std::shared_ptr<const CHelpersContext> m_pContext;

	void Invalidate(CSlot &Slot)
	{
		if(Slot.m_pRoot)
			Slot.m_pRoot->m_Cancel.store(true, std::memory_order_relaxed);
		Slot.m_pRoot.reset();
		Slot.m_Plan = {};
		Slot.m_HasPlan = false;
		Slot.m_ObservedTick = -1;
		// LastSent survives a root change: one absolute tick has one input.
	}

	void ClearVisual(CBotNet &Bot, int Dummy)
	{
		CSlot &Slot = m_aSlots[Dummy];
		if(Slot.m_RenderOwned && !Bot.m_aDummies[Dummy].m_PathfinderGoActive)
			Bot.m_aDummies[Dummy].m_HelpersPlan.Reset();
		Slot.m_RenderOwned = false;
	}

	void RecordSent(CSlot &Slot, int ActorId, int Tick, const CNetObj_PlayerInput &Input)
	{
		if(!Slot.m_vSentHistory.empty() && Slot.m_vSentHistory.back().first == Tick && Slot.m_LastSentActorId == ActorId)
			Slot.m_vSentHistory.back().second = Input;
		else
		{
			if(Slot.m_LastSentActorId != ActorId || (!Slot.m_vSentHistory.empty() &&
									(int64_t)Slot.m_vSentHistory.back().first + 1 != Tick))
				Slot.m_vSentHistory.clear();
			if(Slot.m_vSentHistory.size() == 32)
				Slot.m_vSentHistory.erase(Slot.m_vSentHistory.begin());
			Slot.m_vSentHistory.emplace_back(Tick, Input);
		}
		Slot.m_LastSentTick = Tick;
		Slot.m_LastSentActorId = ActorId;
		Slot.m_LastSentInput = Input;
	}

	bool SeedRequiredPrefix(const CSlot &Slot, CRoot &Root)
	{
		if(Slot.m_LastSentActorId != Root.m_Request.m_ActorId)
			return true;
		for(const auto &[Tick, Input] : Slot.m_vSentHistory)
		{
			if(Tick <= Root.m_Tick)
				continue;
			if((int64_t)Tick != (int64_t)Root.m_Tick + (int64_t)Root.m_vSentInputs.size() + 1)
				return false;
			Root.m_vSentInputs.push_back(Input);
		}
		return Slot.m_LastSentTick <= Root.m_Tick ||
		       (int64_t)Slot.m_LastSentTick == (int64_t)Root.m_Tick + (int64_t)Root.m_vSentInputs.size();
	}

	void PublishVisual(CBotNet &Bot, int Dummy, int Tick)
	{
		CSlot &Slot = m_aSlots[Dummy];
		if(!Slot.m_HasPlan)
		{
			ClearVisual(Bot, Dummy);
			return;
		}
		CHelpersPlan &Cache = Bot.m_aDummies[Dummy].m_HelpersPlan;
		Cache.vPath = Slot.m_Plan.m_vPath;
		Cache.NumTicks = (int)Slot.m_Plan.m_vInputs.size();
		Cache.CurrentTick = (int)std::clamp<int64_t>((int64_t)Tick - Slot.m_Plan.m_RootTick, 0, Cache.NumTicks);
		Cache.ComputeTick = Slot.m_Plan.m_RootTick;
		Slot.m_RenderOwned = true;
	}

	void Worker()
	{
		std::unique_lock<std::mutex> Lock(m_Mutex);
		while(!m_Stopping)
		{
			std::shared_ptr<CRoot> pRoot;
			for(int Offset = 0; Offset < MAX_DUMMIES; ++Offset)
			{
				const int Dummy = (m_NextSlot + Offset) % MAX_DUMMIES;
				const auto &pCandidate = m_aSlots[Dummy].m_pRoot;
				if(pCandidate && pCandidate->m_Queued && !pCandidate->m_Cancel.load(std::memory_order_relaxed))
				{
					pRoot = pCandidate;
					pRoot->m_Queued = false;
					m_NextSlot = (Dummy + 1) % MAX_DUMMIES;
					break;
				}
			}
			if(!pRoot)
			{
				m_Condition.wait(Lock);
				continue;
			}
			Lock.unlock();
			CHelpersResult Result;
			const bool Succeeded = PfRunHelpersSearch(pRoot->m_Request, pRoot->m_Cancel, Result);
			Lock.lock();
			if(!m_Stopping && !pRoot->m_Cancel.load(std::memory_order_relaxed) &&
				m_aSlots[pRoot->m_Dummy].m_pRoot == pRoot)
			{
				pRoot->m_Done = true;
				pRoot->m_Succeeded = Succeeded;
				pRoot->m_Output = std::move(Result);
				pRoot->m_HasOutput = true;
				m_Condition.notify_all();
			}
		}
	}

	void Stop()
	{
		{
			std::lock_guard<std::mutex> Lock(m_Mutex);
			if(m_Stopping && !m_Worker.joinable())
				return;
			m_Stopping = true;
			for(CSlot &Slot : m_aSlots)
				if(Slot.m_pRoot)
					Slot.m_pRoot->m_Cancel.store(true, std::memory_order_relaxed);
		}
		m_Condition.notify_all();
		if(m_Worker.joinable())
			m_Worker.join();
		// No request, prefix callback or private world is alive on the worker.
		std::lock_guard<std::mutex> Lock(m_Mutex);
		for(CSlot &Slot : m_aSlots)
		{
			Invalidate(Slot);
			Slot.m_ReleasePending = Slot.m_ReleasePending || Slot.m_OwnedInput;
			Slot.m_OwnedInput = false;
		}
		m_pContext.reset();
	}

	void Start()
	{
		if(m_Worker.joinable())
			return;
		m_Stopping = false;
		m_Worker = std::thread(&CImpl::Worker, this);
	}

	bool Consume(CSlot &Slot)
	{
		const auto &pRoot = Slot.m_pRoot;
		if(!pRoot || !pRoot->m_HasOutput)
			return true;
		pRoot->m_HasOutput = false;
		const CHelpersResult &Result = pRoot->m_Output;
		bool Valid = pRoot->m_Succeeded && !pRoot->m_Cancel.load(std::memory_order_relaxed) &&
			     Result.m_RootTick == pRoot->m_Tick && !Result.m_vInputs.empty() &&
			     Result.m_vSamples.size() == Result.m_vInputs.size() + 1 &&
			     Result.m_vPath.size() == Result.m_vSamples.size() &&
			     Result.m_vInputs.size() <= (size_t)pRoot->m_Request.m_MaxTicks &&
			     Result.m_vInputs.size() >= pRoot->m_vSentInputs.size();
		if(Valid)
			for(size_t I = 0; I < pRoot->m_vSentInputs.size(); ++I)
				if(!HelpersSameInput(pRoot->m_vSentInputs[I], Result.m_vInputs[I]))
				{
					Valid = false;
					break;
				}
		if(!Valid)
		{
			Invalidate(Slot);
			return false;
		}
		Slot.m_Plan = std::move(pRoot->m_Output);
		Slot.m_HasPlan = true;
		return true;
	}

	void Retire(CBotNet &Bot, CGameClient &Game, int Dummy)
	{
		CSlot &Slot = m_aSlots[Dummy];
		Invalidate(Slot);
		ClearVisual(Bot, Dummy);
		Slot.m_ReleasePending = Slot.m_ReleasePending || Slot.m_OwnedInput;
		Slot.m_OwnedInput = false;
		if(!HelpersConnected(Game, Dummy) || HelpersOtherOwner(Bot, Game, Dummy))
		{
			// The next owner supplies its own counters and input. Do not inject
			// a Helpers release into TAS, a macro, or the active player's tick.
			Slot.m_ReleasePending = false;
			Slot.m_LastSentTick = -1;
			Slot.m_vSentHistory.clear();
		}
	}

	void Queue(CGameClient &Game, int Dummy, const CHelpersSettings &Settings, const CHelpersTarget &Target)
	{
		CSlot &Slot = m_aSlots[Dummy];
		auto pWorld = std::make_shared<CGameWorld>();
		if(!pWorld->CopyWorldForSimulation(Game.m_PredictedWorld))
			return;
		auto pRoot = std::make_shared<CRoot>();
		pRoot->m_Epoch = ++m_NextEpoch;
		pRoot->m_Dummy = Dummy;
		pRoot->m_Tick = pWorld->GameTick();
		pRoot->m_Settings = Settings;
		pRoot->m_pContext = m_pContext;
		CHelpersRequest &Request = pRoot->m_Request;
		Request.m_pWorld = std::move(pWorld);
		Request.m_ActorId = Game.m_aLocalIds[Dummy];
		Request.m_TargetId = Target.m_Id;
		Request.m_Task = Target.m_Task;
		Request.m_Effort = 1;
		Request.m_BudgetMs = 12;
		Request.m_MaxExpansions = 1024;
		// A normal freeze lasts longer than the old entire planning horizon.
		// Keep time for the native countdown and movement on both sides of it.
		Request.m_MaxTicks = (int)std::clamp<int64_t>(120 + (int64_t)std::max(0, Request.m_pWorld->PredictionConfig().m_SvFreezeDelay) *
									      Request.m_pWorld->GameTickSpeed(),
			120, 1024);
		Request.m_FireDistance = (float)Settings.m_FireDistance;
		Request.m_HookDistance = (float)Settings.m_HookDistance;
		Request.m_StandDistance = (float)(Target.m_Task == EHelpersTask::ESCORT ? Settings.m_MainStandDistance : Settings.m_StandDistance);
		Request.m_vExternalInputs = HelpersExternalInputs(Game, Request.m_ActorId, pRoot->m_Tick, Request.m_MaxTicks);
		CCharacter *pActor = Request.m_pWorld->GetCharacterById(Request.m_ActorId);
		if(!pActor)
			return;
		pRoot->m_RootInput = pActor->GetLatestInput();
		if(const int *pInput = Game.Client()->GetInput(pRoot->m_Tick, Dummy))
		{
			const auto &Input = *reinterpret_cast<const CNetObj_PlayerInput *>(pInput);
			// With dummy prediction disabled or different connection clocks,
			// the common world may not have consumed this connection's input.
			// Keep the native root intact and wait for an aligned prediction.
			if(!HelpersSameCounters(Input, pRoot->m_RootInput))
				return;
			pRoot->m_RootInput = Input;
		}
		// An input callback can precede OnPrediction for the same frame. Its
		// already emitted future tick belongs to this new root's prefix too.
		if(!SeedRequiredPrefix(Slot, *pRoot))
			return;
		const uint64_t Epoch = pRoot->m_Epoch;
		const std::weak_ptr<CRoot> WeakRoot = pRoot;
		Request.m_GetRequiredPrefix = [this, WeakRoot, Epoch](std::vector<CNetObj_PlayerInput> &vInputs) {
			std::lock_guard<std::mutex> Lock(m_Mutex);
			const auto pLocked = WeakRoot.lock();
			if(m_Stopping || !pLocked || pLocked->m_Epoch != Epoch ||
				pLocked->m_Cancel.load(std::memory_order_relaxed) || m_aSlots[pLocked->m_Dummy].m_pRoot != pLocked)
				return false;
			vInputs = pLocked->m_vSentInputs;
			return true;
		};
		Slot.m_pRoot = std::move(pRoot);
		Slot.m_ActorId = Request.m_ActorId;
		Slot.m_ObservedTick = Game.m_PredictedWorld.GameTick();
		Slot.m_Observed = {CHelpersCharacterState::Capture(Game.m_PredictedWorld, Request.m_ActorId),
			CHelpersCharacterState::Capture(Game.m_PredictedWorld, Request.m_TargetId)};
		Start();
		m_Condition.notify_one();
	}

	void Update(CBotNet &Bot, CGameClient &Game, bool PredictionCompleted)
	{
		if(!HelpersOnline(Game) || HelpersTasOwnsInput(Game) || !g_Config.m_KxHelpers)
		{
			Stop();
			std::lock_guard<std::mutex> Lock(m_Mutex);
			for(int Dummy = 0; Dummy < MAX_DUMMIES; ++Dummy)
				Retire(Bot, Game, Dummy);
			return;
		}
		if(!Game.m_Snap.m_pLocalInfo || !Game.m_PredictedWorld.Collision() || !Game.m_PredictedWorld.TuningList())
			return;
		const CHelpersSettings Settings = HelpersSettings(Bot);
		CHelpersContext Context;
		if(PredictionCompleted)
			Context = HelpersContext(Game);
		std::lock_guard<std::mutex> Lock(m_Mutex);
		if(PredictionCompleted && (!m_pContext || *m_pContext != Context))
			m_pContext = std::make_shared<CHelpersContext>(std::move(Context));
		const int Tick = Game.m_PredictedWorld.GameTick();
		for(int Dummy = 0; Dummy < MAX_DUMMIES; ++Dummy)
		{
			CSlot &Slot = m_aSlots[Dummy];
			if(!HelpersEligible(Bot, Game, Dummy))
			{
				Retire(Bot, Game, Dummy);
				continue;
			}
			const int ActorId = Game.m_aLocalIds[Dummy];
			if(Slot.m_ActorId != ActorId)
			{
				Invalidate(Slot);
				Slot.m_LastSentTick = -1;
				Slot.m_vSentHistory.clear();
				Slot.m_OwnedInput = false;
				Slot.m_ReleasePending = false;
				Slot.m_ActorId = ActorId;
			}
			// Accept a completed mailbox before testing whether a fresh root
			// is needed. Advancing prediction alone never cancels a pending job.
			Consume(Slot);
			if(Slot.m_pRoot && Slot.m_pRoot->m_Settings != Settings)
				Invalidate(Slot);
			if(!PredictionCompleted)
			{
				PublishVisual(Bot, Dummy, Tick);
				continue;
			}
			const CHelpersTarget Target = HelpersSelectTarget(Game, ActorId, Settings);
			if(HelpersEscortStanding(Game, ActorId, Target, Settings))
			{
				Invalidate(Slot);
				ClearVisual(Bot, Dummy);
				continue;
			}
			if(Slot.m_pRoot)
			{
				const auto &Root = *Slot.m_pRoot;
				const int64_t Depth = (int64_t)Tick - Root.m_Tick;
				bool Invalid = Root.m_pContext != m_pContext || Root.m_Request.m_TargetId != Target.m_Id ||
					       Root.m_Request.m_Task != Target.m_Task || Depth < 0 ||
					       Depth >= std::max(1, Game.m_PredictedWorld.GameTickSpeed() / 5) ||
					       Depth > (int64_t)Root.m_vSentInputs.size() || Tick < Slot.m_ObservedTick ||
					       !HelpersSameExternal(Root.m_Request.m_vExternalInputs,
						       HelpersExternalInputs(Game, ActorId, Root.m_Tick, Root.m_Request.m_MaxTicks), Tick);
				if(!Invalid && Slot.m_ObservedTick == Tick)
					Invalid = !HelpersMatchesSample(Slot.m_Observed, Game.m_PredictedWorld, ActorId, Target.m_Id);
				if(!Invalid && Slot.m_HasPlan)
					Invalid = Depth >= (int64_t)Slot.m_Plan.m_vSamples.size() ||
						  !HelpersMatchesSample(Slot.m_Plan.m_vSamples[(size_t)Depth], Game.m_PredictedWorld, ActorId, Target.m_Id) ||
						  (size_t)Depth >= Slot.m_Plan.m_vInputs.size();
				if(Invalid)
					Invalidate(Slot);
			}
			if(!Slot.m_pRoot)
				Queue(Game, Dummy, Settings, Target);
			else
			{
				Slot.m_ObservedTick = Tick;
				Slot.m_Observed = {CHelpersCharacterState::Capture(Game.m_PredictedWorld, ActorId),
					CHelpersCharacterState::Capture(Game.m_PredictedWorld, Target.m_Id)};
			}
			PublishVisual(Bot, Dummy, Tick);
		}
	}

	CNetObj_PlayerInput PreviousInput(CGameClient &Game, const CSlot &Slot, int Dummy, int Tick, const CNetObj_PlayerInput &Fallback)
	{
		if(Tick > std::numeric_limits<int>::min())
			if(const int *pInput = Game.Client()->GetInput(Tick - 1, Dummy))
				return *reinterpret_cast<const CNetObj_PlayerInput *>(pInput);
		if(Slot.m_LastSentActorId == Game.m_aLocalIds[Dummy] && (int64_t)Slot.m_LastSentTick + 1 == Tick)
			return Slot.m_LastSentInput;
		if(CCharacter *pActor = Game.m_PredictedWorld.GetCharacterById(Game.m_aLocalIds[Dummy]))
			return pActor->GetLatestInput();
		return Fallback;
	}

	bool ApplyInput(CBotNet &Bot, CGameClient &Game, int Dummy, CNetObj_PlayerInput &Input)
	{
		if(Dummy < 0 || Dummy >= MAX_DUMMIES || !HelpersOnline(Game))
			return false;
		std::lock_guard<std::mutex> Lock(m_Mutex);
		CSlot &Slot = m_aSlots[Dummy];
		if(!HelpersConnected(Game, Dummy) || HelpersOtherOwner(Bot, Game, Dummy))
		{
			Retire(Bot, Game, Dummy);
			return false;
		}
		const int ActorId = Game.m_aLocalIds[Dummy];
		const int Tick = Game.Client()->PredGameTick(Dummy);
		const bool Eligible = HelpersEligible(Bot, Game, Dummy);
		if(!Eligible)
			Retire(Bot, Game, Dummy);
		// An eligibility change cannot rewrite an already sent input. Keep a
		// pending release for the next tick, after honoring other input owners.
		if(Slot.m_LastSentTick == Tick && Slot.m_LastSentActorId == ActorId)
		{
			Input = Slot.m_LastSentInput;
			return true;
		}
		if(!Eligible)
		{
			if(!Slot.m_ReleasePending)
				return false;
			Input = HelpersReleaseInput(PreviousInput(Game, Slot, Dummy, Tick, Input));
			RecordSent(Slot, ActorId, Tick, Input);
			Slot.m_ReleasePending = false;
			return true;
		}
		const CNetObj_PlayerInput Previous = PreviousInput(Game, Slot, Dummy, Tick, Input);
		if((Slot.m_LastSentActorId >= 0 && Slot.m_LastSentActorId != ActorId) ||
			(Slot.m_LastSentTick >= 0 && (int64_t)Tick != (int64_t)Slot.m_LastSentTick + 1))
			Invalidate(Slot);
		Slot.m_ActorId = ActorId;
		const CHelpersSettings Settings = HelpersSettings(Bot);
		const CHelpersTarget Target = HelpersSelectTarget(Game, ActorId, Settings);
		// MStand Dist is a stop condition, including for a previously planned
		// approach. Never keep following Main's velocity inside this radius.
		if(HelpersEscortStanding(Game, ActorId, Target, Settings))
		{
			Invalidate(Slot);
			ClearVisual(Bot, Dummy);
		}
		else
			Consume(Slot);
		bool UsePlan = false;
		if(Slot.m_pRoot)
		{
			const auto &Root = *Slot.m_pRoot;
			const int64_t Index = (int64_t)Tick - Root.m_Tick - 1;
			bool Invalid = Root.m_Request.m_ActorId != ActorId || Root.m_Settings != Settings ||
				       Root.m_Request.m_TargetId != Target.m_Id || Root.m_Request.m_Task != Target.m_Task ||
				       Root.m_Request.m_pWorld->PredictionConfig() != Game.m_PredictedWorld.PredictionConfig() ||
				       !HelpersSameExternal(Root.m_Request.m_vExternalInputs,
					       HelpersExternalInputs(Game, ActorId, Root.m_Tick, Root.m_Request.m_MaxTicks), Game.m_PredictedWorld.GameTick()) ||
				       (int64_t)Game.m_PredictedWorld.GameTick() != (int64_t)Tick - 1 ||
				       Index < 0 || Index != (int64_t)Root.m_vSentInputs.size() ||
				       Index >= std::max(1, Game.m_PredictedWorld.GameTickSpeed() / 5);
			if(!Invalid)
			{
				const CNetObj_PlayerInput &ExpectedPrevious = Index > 0 ? Root.m_vSentInputs[(size_t)Index - 1] :
											  Root.m_RootInput;
				Invalid = !HelpersSameCounters(Previous, ExpectedPrevious);
			}
			if(!Invalid && Slot.m_HasPlan)
			{
				Invalid = Index >= (int64_t)Slot.m_Plan.m_vInputs.size() ||
					  !HelpersMatchesSample(Slot.m_Plan.m_vSamples[(size_t)Index], Game.m_PredictedWorld,
						  ActorId, Root.m_Request.m_TargetId);
				UsePlan = !Invalid;
			}
			if(Invalid)
				Invalidate(Slot);
			else if(UsePlan)
				Input = Slot.m_Plan.m_vInputs[(size_t)Index];
		}
		if(!UsePlan)
			Input = HelpersReleaseInput(Previous);
		// The same mutex protects publishing and appending the real input.
		// A provisional result cannot replace any command after it was sent.
		if(Slot.m_pRoot)
			Slot.m_pRoot->m_vSentInputs.push_back(Input);
		Slot.m_OwnedInput = true;
		Slot.m_ReleasePending = false;
		RecordSent(Slot, ActorId, Tick, Input);
		PublishVisual(Bot, Dummy, Game.m_PredictedWorld.GameTick());
		return true;
	}
};

CHelpersController::CHelpersController() :
	m_pImpl(std::make_unique<CImpl>())
{
}

CHelpersController::~CHelpersController()
{
	Stop();
}

void CHelpersController::Stop()
{
	m_pImpl->Stop();
}

void CHelpersController::Update(CBotNet &Bot, CGameClient &Game)
{
	m_pImpl->Update(Bot, Game, false);
}

void CHelpersController::OnPrediction(CBotNet &Bot, CGameClient &Game)
{
	m_pImpl->Update(Bot, Game, true);
}

bool CHelpersController::ApplyInput(CBotNet &Bot, CGameClient &Game, int Dummy, CNetObj_PlayerInput &Input)
{
	return m_pImpl->ApplyInput(Bot, Game, Dummy, Input);
}
