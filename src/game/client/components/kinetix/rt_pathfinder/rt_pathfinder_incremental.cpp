#include "rt_pathfinder_simulation.h"

#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <list>
#include <memory>
#include <set>
#include <thread>
#include <vector>

namespace
{
	using TClock = std::chrono::steady_clock;

	CBotNet::PfAState CharacterState(const CCharacter &Character)
	{
		const CCharacterCore &Core = *Character.Core();
		return {Core.m_Pos, Core.m_Vel, Core.m_HookPos, Core.m_HookDir,
			Core.m_HookState, Core.m_HookTick, Core.m_Jumped, Core.m_JumpedTotal};
	}

	bool SameControl(const CNetObj_PlayerInput &A, const CNetObj_PlayerInput &B)
	{
		return A.m_Direction == B.m_Direction && A.m_Jump == B.m_Jump && A.m_Hook == B.m_Hook &&
		       A.m_TargetX == B.m_TargetX && A.m_TargetY == B.m_TargetY;
	}

	bool SameInput(const CNetObj_PlayerInput &A, const CNetObj_PlayerInput &B)
	{
		return A.m_Direction == B.m_Direction && A.m_TargetX == B.m_TargetX && A.m_TargetY == B.m_TargetY &&
		       A.m_Jump == B.m_Jump && A.m_Fire == B.m_Fire && A.m_Hook == B.m_Hook &&
		       A.m_PlayerFlags == B.m_PlayerFlags && A.m_WantedWeapon == B.m_WantedWeapon &&
		       A.m_NextWeapon == B.m_NextWeapon && A.m_PrevWeapon == B.m_PrevWeapon;
	}

	// A prefix trie, deliberately without a quantized physical-state deduplication
	// key. Only identical inputs from the very same parent share a transition.
	// Checkpoints plus at most CHECKPOINT_INTERVAL-1 ticks restore the whole world.
	class CIncrementalSearch
	{
		struct SEntry
		{
			float m_F;
			float m_H;
			int m_Id;
			bool operator<(const SEntry &Other) const
			{
				if(m_F != Other.m_F)
					return m_F < Other.m_F;
				if(m_H != Other.m_H)
					return m_H < Other.m_H;
				return m_Id < Other.m_Id;
			}
		};
		using TQueue = std::set<SEntry>;
		struct SNode
		{
			CBotNet::PfAState m_State{};
			CNetObj_PlayerInput m_Input{};
			std::unique_ptr<CRtPfSimulationSnapshot> m_pCheckpoint;
			size_t m_CheckpointBytes = 0;
			TQueue::iterator m_QueueIterator;
			std::list<int>::iterator m_AgeIterator;
			int m_Parent = -1;
			int m_FirstChild = -1;
			int m_NextSibling = -1;
			int m_Depth = 0;
			int m_Cursor = 0;
			int m_Freeze = 0;
			int m_Changes = 0;
			float m_H = 0.0f;
			int m_Queue = -1;
			bool m_Grounded = false;
			bool m_Wall = false;
			bool m_Published = false;
			int m_PreferredDirection = 1;
		};
		// Stable IDs with releasable node allocations: pruning must return memory,
		// rather than leave a permanently full high-water deque of empty nodes.
		class CNodePool
		{
			std::deque<std::unique_ptr<SNode>> m_vSlots;

		public:
			size_t size() const { return m_vSlots.size(); }
			bool empty() const { return m_vSlots.empty(); }
			bool Contains(int Id) const { return Id >= 0 && Id < (int)size() && m_vSlots[Id] != nullptr; }
			SNode &operator[](int Id) { return *m_vSlots[Id]; }
			const SNode &operator[](int Id) const { return *m_vSlots[Id]; }
			void emplace_back() { m_vSlots.emplace_back(std::make_unique<SNode>()); }
			void Create(int Id) { m_vSlots[Id] = std::make_unique<SNode>(); }
			void Release(int Id) { m_vSlots[Id].reset(); }
		};
		struct SJob
		{
			int m_Origin = -1;
			int m_Current = -1;
			int m_Held = 0;
			int m_Queue = 0;
			int m_ActionOrdinal = -1;
			int m_RestoreCursor = -1;
			bool m_Restored = false;
			bool m_MoveRoot = false;
			bool m_FollowInput = false;
			CNetObj_PlayerInput m_Input{};
			std::vector<int> m_vReplay;
		};
		static constexpr int CHECKPOINT_INTERVAL = 16;
		static constexpr int HOOK_ANGLES = 256;
		// Continuation, release (3 directions x 2 jump states), held hook, then
		// progressively finer hook directions including simultaneous jump+hook.
		static constexpr int NUM_ACTIONS = 13 + HOOK_ANGLES * 6;
		const CBotNet::PfAStarRunContext &m_Run;
		CNodePool m_vNodes;
		std::vector<int> m_vFree;
		std::array<TQueue, 2> m_aOpen;
		std::list<int> m_Age;
		std::array<double, 3> m_aService{};
		std::unique_ptr<CRtPfSimulationSnapshot> m_pModel;
		std::unique_ptr<CGameWorld> m_pWorld;
		std::vector<CBotNet::SRtPfExternalInput> m_vExternalInputs;
		SJob m_Job;
		size_t m_CheckpointBytes = 0;
		size_t m_ModelBytes = 0;
		size_t m_ScratchBytes = 0;
		size_t m_RootReserve = 0;
		size_t m_CollectCursor = 0;
		size_t m_RekeyCursor = 0;
		int m_Root = -1;
		int m_Best = -1;
		int m_Goal = -1;
		int m_PendingRoot = -1;
		int m_Pinned = -1;
		int m_LiveNodes = 0;
		int m_LocalId;
		int m_StartTick;
		bool m_Rekey = false;
		bool m_TargetValid = false;
		vec2 m_Target{};
		std::vector<float> m_vGuide;
		std::deque<int> m_GuideOpen;
		bool m_GuideComplete = false;
		bool m_Failed = false;

		float Heuristic(vec2 Pos) const
		{
			if(m_Run.TargetValid)
			{
				const int X = (int)floorf(Pos.x / 32.0f);
				const int Y = (int)floorf(Pos.y / 32.0f);
				if(!m_vGuide.empty() && X >= 0 && Y >= 0 && X < m_Run.MapWidth && Y < m_Run.MapHeight &&
					m_vGuide[Y * m_Run.MapWidth + X] < 1e17f)
					return m_vGuide[Y * m_Run.MapWidth + X] * 3.2f +
					       std::max(0.0f, distance(Pos, m_Run.TargetPoint) - m_Run.GoalRadius) / 1000.0f;
				return std::max(0.0f, distance(Pos, m_Run.TargetPoint) - m_Run.GoalRadius) / 10.0f;
			}
			const int X = (int)floorf(Pos.x / 32.0f);
			const int Y = (int)floorf(Pos.y / 32.0f);
			if(m_Run.pFlowField && X >= 0 && Y >= 0 && X < m_Run.MapWidth && Y < m_Run.MapHeight)
			{
				const float Flow = m_Run.pFlowField[Y * m_Run.MapWidth + X];
				if(Flow < 1e17f)
					return Flow * 2.0f;
			}
			float Best = 1e18f;
			if(m_Run.pGoalTiles)
				for(const vec2 &Goal : *m_Run.pGoalTiles)
					Best = std::min(Best, distance(Pos, Goal) / 10.0f);
			return Best;
		}

		bool IsGoal(vec2 Pos) const
		{
			if(m_Run.TargetValid)
				return distance(Pos, m_Run.TargetPoint) <= m_Run.GoalRadius;
			if(!m_TargetValid && m_Run.GoalRadius > 0.0f)
				return false;
			const int X = (int)floorf(Pos.x / 32.0f);
			const int Y = (int)floorf(Pos.y / 32.0f);
			if(X < 0 || Y < 0 || X >= m_Run.MapWidth || Y >= m_Run.MapHeight)
				return false;
			const int Index = Y * m_Run.MapWidth + X;
			if(m_Run.pCustomFinishGrid)
				return m_Run.pCustomFinishGrid[Index] != 0;
			const CCollision *pCollision = m_pWorld->Collision();
			return pCollision->GetTileIndex(Index) == TILE_FINISH || pCollision->GetFrontTileIndex(Index) == TILE_FINISH;
		}

		int PreferredDirection(const SNode &Node) const
		{
			if(m_Run.TargetValid)
				return m_Run.TargetPoint.x >= Node.m_State.Pos.x ? 1 : -1;
			const int X = (int)floorf(Node.m_State.Pos.x / 32.0f);
			const int Y = (int)floorf(Node.m_State.Pos.y / 32.0f);
			if(m_Run.pFlowField && X > 0 && Y >= 0 && X + 1 < m_Run.MapWidth && Y < m_Run.MapHeight)
			{
				const int Index = Y * m_Run.MapWidth + X;
				return m_Run.pFlowField[Index + 1] < m_Run.pFlowField[Index - 1] ? 1 : -1;
			}
			return Node.m_State.Vel.x >= 0.0f ? 1 : -1;
		}

		CNetObj_PlayerInput Action(const SNode &Node) const
		{
			CNetObj_PlayerInput Input = Node.m_Input;
			const int Ordinal = Node.m_Cursor;
			if(Ordinal == 0)
				return Input;
			const int Group = Ordinal <= 12 ? (Ordinal - 1) % 6 : (Ordinal - 13) % 6;
			const int Preferred = Node.m_PreferredDirection;
			const int aDirections[] = {Preferred, 0, -Preferred};
			Input.m_Direction = aDirections[Group % 3];
			Input.m_Jump = Group / 3;
			Input.m_Hook = Ordinal > 6;
			Input.m_TargetX = Node.m_Input.m_TargetX;
			Input.m_TargetY = Node.m_Input.m_TargetY;
			if(Ordinal >= 13)
			{
				// Bit reversal opens 0, 180, 90, 270 degrees before subdividing
				// those arcs. No full fan or hook-cache build blocks the first job.
				unsigned Bits = (unsigned)((Ordinal - 13) / 6);
				unsigned Reversed = 0;
				for(int Bit = 0; Bit < 8; ++Bit)
				{
					Reversed = (Reversed << 1) | (Bits & 1);
					Bits >>= 1;
				}
				const float Angle = -pi / 2.0f + (float)Reversed * (2.0f * pi / HOOK_ANGLES);
				Input.m_TargetX = round_to_int(cosf(Angle) * 1000.0f);
				Input.m_TargetY = round_to_int(sinf(Angle) * 1000.0f);
			}
			if(Input.m_TargetX == 0 && Input.m_TargetY == 0)
				Input.m_TargetY = -1;
			return Input;
		}

		void Unqueue(int Id)
		{
			SNode &Node = m_vNodes[Id];
			if(Node.m_Queue < 0)
				return;
			m_aOpen[Node.m_Queue].erase(Node.m_QueueIterator);
			m_Age.erase(Node.m_AgeIterator);
			Node.m_Queue = -1;
		}

		int ActionCount(const SNode &Node) const
		{
			return Node.m_State.HookState == HOOK_IDLE ? NUM_ACTIONS : 13;
		}

		void Queue(int Id, int QueueId)
		{
			SNode &Node = m_vNodes[Id];
			if(Node.m_Queue >= 0 || Node.m_Cursor >= ActionCount(Node))
				return;
			Node.m_H = Heuristic(Node.m_State.Pos);
			const float Weight = m_Run.Effort == 6 ? m_Run.Weight / 100.0f : 1.5f + m_Run.Effort * 0.3f;
			Node.m_QueueIterator = m_aOpen[QueueId].insert({Node.m_Depth + Weight * Node.m_H, Node.m_H, Id}).first;
			m_Age.push_back(Id);
			Node.m_AgeIterator = std::prev(m_Age.end());
			Node.m_Queue = QueueId;
		}

		bool Reachable(int Id) const
		{
			if(!m_vNodes.Contains(Id) || m_Root < 0)
				return false;
			while(Id >= 0 && m_vNodes[Id].m_Depth > m_vNodes[m_Root].m_Depth)
				Id = m_vNodes[Id].m_Parent;
			return Id == m_Root;
		}

		void Consider(int Id)
		{
			const SNode &Node = m_vNodes[Id];
			if(IsGoal(Node.m_State.Pos) && (m_Goal < 0 || Node.m_Depth < m_vNodes[m_Goal].m_Depth ||
							       (Node.m_Depth == m_vNodes[m_Goal].m_Depth && Node.m_Changes < m_vNodes[m_Goal].m_Changes)))
				m_Goal = Id;
			const int Minimum = m_Run.LiveBufferLimit > 0 ? std::min(3, m_Run.LiveBufferLimit) : 3;
			if(Node.m_Depth < m_vNodes[m_Root].m_Depth + Minimum)
				return;
			if(m_Best < 0 || Node.m_H < m_vNodes[m_Best].m_H ||
				(Node.m_H == m_vNodes[m_Best].m_H && Node.m_Changes < m_vNodes[m_Best].m_Changes))
				m_Best = Id;
		}

		int FindChild(int Parent, const CNetObj_PlayerInput &Input) const
		{
			for(int Id = m_vNodes[Parent].m_FirstChild; Id >= 0; Id = m_vNodes[Id].m_NextSibling)
				if(SameInput(m_vNodes[Id].m_Input, Input))
					return Id;
			return -1;
		}

		bool Tick(const CNetObj_PlayerInput &Input)
		{
			CCharacter *pCharacter = m_pWorld->GetCharacterById(m_LocalId);
			if(!pCharacter)
				return false;
			const vec2 Previous = pCharacter->m_Pos;
			const int PreviousFreeze = pCharacter->m_FreezeTime;
			const int NextTick = m_pWorld->GameTick() + 1;
			const auto RepeatsEnd = std::lower_bound(m_vExternalInputs.begin(), m_vExternalInputs.end(), 0,
				[](const auto &Entry, int Tick) { return Entry.Tick < Tick; });
			const auto RemoteBegin = std::lower_bound(RepeatsEnd, m_vExternalInputs.end(), NextTick,
				[](const auto &Entry, int Tick) { return Entry.Tick < Tick; });
			auto Dispatch = [&](bool Direct) {
				auto Apply = [&](int Id, const CNetObj_PlayerInput &Value) {
					if(CCharacter *pChar = m_pWorld->GetCharacterById(Id))
					{
						if(Direct)
							pChar->OnDirectInput(&Value);
						else
							pChar->OnPredictedInput(&Value);
					}
				};
				bool LocalApplied = false;
				for(auto It = m_vExternalInputs.begin(); It != RepeatsEnd; ++It)
				{
					if(!LocalApplied && m_LocalId < It->ClientId)
					{
						Apply(m_LocalId, Input);
						LocalApplied = true;
					}
					Apply(It->ClientId, It->Input);
				}
				if(!LocalApplied)
					Apply(m_LocalId, Input);
				for(auto It = RemoteBegin; It != m_vExternalInputs.end() && It->Tick == NextTick; ++It)
					Apply(It->ClientId, It->Input);
			};
			Dispatch(true);
			++m_pWorld->m_GameTick;
			Dispatch(false);
			m_pWorld->Tick();
			m_ScratchBytes = m_pWorld->SimulationMemoryUsage();
			pCharacter = m_pWorld->GetCharacterById(m_LocalId);
			if(!pCharacter)
				return false;
			const CCharacterCore &Core = *pCharacter->Core();
			const vec2 Pos = Core.m_Pos;
			if(!std::isfinite(Pos.x) || !std::isfinite(Pos.y) || !std::isfinite(Core.m_Vel.x) || !std::isfinite(Core.m_Vel.y) ||
				Pos.x < -6400.0f || Pos.y < -6400.0f || Pos.x > (m_Run.MapWidth + 200) * 32.0f || Pos.y > (m_Run.MapHeight + 200) * 32.0f)
				return false;
			if(PfLineTouchesForbidden(m_Run.pForbiddenGrid, m_Run.MapWidth, m_Run.MapHeight, Previous, Pos))
				return false;
			if(!Core.m_Super && !Core.m_Invincible)
			{
				const CCollision *pCollision = m_pWorld->Collision();
				for(const float X : {-28.0f / 3.0f, 28.0f / 3.0f})
					for(const float Y : {-28.0f / 3.0f, 28.0f / 3.0f})
						if(pCollision->GetCollisionAt(Pos.x + X, Pos.y + Y) == TILE_DEATH ||
							pCollision->GetFrontCollisionAt(Pos.x + X, Pos.y + Y) == TILE_DEATH)
							return false;
				if(!m_Run.FreezeSupport && ((pCharacter->m_FreezeTime > 0 && PreviousFreeze <= 0) ||
								   Core.m_DeepFrozen || Core.m_LiveFrozen || (Core.m_IsInFreeze && PreviousFreeze <= 0)))
					return false;
			}
			return true;
		}

		void FinishJob(bool Retry = false)
		{
			const int Origin = m_Job.m_Origin;
			const int Current = m_Job.m_Current;
			const bool Moving = m_Job.m_MoveRoot;
			const int Ordinal = m_Job.m_ActionOrdinal;
			m_Job = {};
			if(Retry && Ordinal >= 0 && Reachable(Origin))
				m_vNodes[Origin].m_Cursor = std::min(m_vNodes[Origin].m_Cursor, Ordinal);
			if(!Moving && Current >= 0 && Current != Origin && Reachable(Current))
			{
				Unqueue(Current);
				Queue(Current, 0);
			}
			if(!Moving && Origin >= 0 && Reachable(Origin))
				Queue(Origin, 1);
		}

		void FailJob()
		{
			m_Failed = true;
			m_PendingRoot = -1;
			FinishJob();
		}

		bool StartRestore(int Id)
		{
			m_Job.m_vReplay.clear();
			int Checkpoint = Id;
			while(Checkpoint >= 0 && !m_vNodes[Checkpoint].m_pCheckpoint)
			{
				m_Job.m_vReplay.push_back(Checkpoint);
				Checkpoint = m_vNodes[Checkpoint].m_Parent;
			}
			if(Checkpoint < 0 || !m_vNodes[Checkpoint].m_pCheckpoint->Restore(*m_pWorld))
				return false;
			m_ScratchBytes = m_pWorld->SimulationMemoryUsage();
			m_Job.m_RestoreCursor = (int)m_Job.m_vReplay.size() - 1;
			m_Job.m_Restored = true;
			return true;
		}

		void EraseLeaf(int Id, bool Retry)
		{
			SNode &Node = m_vNodes[Id];
			Unqueue(Id);
			const int Parent = Node.m_Parent;
			if(Node.m_Parent >= 0)
			{
				int *pLink = &m_vNodes[Node.m_Parent].m_FirstChild;
				while(*pLink >= 0 && *pLink != Id)
					pLink = &m_vNodes[*pLink].m_NextSibling;
				if(*pLink == Id)
					*pLink = Node.m_NextSibling;
			}
			m_CheckpointBytes -= Node.m_CheckpointBytes;
			m_vNodes.Release(Id);
			m_vFree.push_back(Id);
			--m_LiveNodes;
			if(Retry && Parent >= 0)
			{
				// Re-enumeration traverses retained edges without simulation. The
				// evicted transition becomes available again when capacity returns.
				m_vNodes[Parent].m_Cursor = 0;
				Queue(Parent, 1);
			}
		}

		void CollectOne(bool Pressure)
		{
			if(m_vNodes.empty())
				return;
			const int Id = (int)(m_CollectCursor++ % m_vNodes.size());
			if(!m_vNodes.Contains(Id))
				return;
			const SNode &Node = m_vNodes[Id];
			// A cached follow target is pending before Step installs its move job.
			// Missing-edge follows pin their origin/current through the same checks.
			if(Id == m_Root || Id == m_PendingRoot || Node.m_FirstChild >= 0 ||
				Node.m_Published || Id == m_Pinned || Id == m_Best || Id == m_Goal || Id == m_Job.m_Current || Id == m_Job.m_Origin)
				return;
			const bool Retained = Reachable(Id);
			if(Pressure || !Retained)
				EraseLeaf(Id, Retained);
		}

		int Allocate()
		{
			++m_LiveNodes;
			if(m_vFree.empty())
			{
				m_vNodes.emplace_back();
				return (int)m_vNodes.size() - 1;
			}
			const int Id = m_vFree.back();
			m_vFree.pop_back();
			m_vNodes.Create(Id);
			return Id;
		}

	public:
		CIncrementalSearch(const CBotNet::PfAStarRunContext &Run, int LocalId, int StartTick,
			std::vector<CBotNet::SRtPfExternalInput> vExternalInputs = {}) :
			m_Run(Run), m_pWorld(std::make_unique<CGameWorld>()), m_vExternalInputs(std::move(vExternalInputs)), m_LocalId(LocalId), m_StartTick(StartTick)
		{
		}

		~CIncrementalSearch()
		{
			m_pWorld.reset();
		}

		bool Init(std::unique_ptr<CRtPfSimulationSnapshot> pSnapshot)
		{
			if(!pSnapshot || !pSnapshot->Restore(*m_pWorld))
				return false;
			if(m_pWorld->GameTick() != m_StartTick)
				return false;
			if(!m_Run.RtPlayerPrediction)
			{
				m_vExternalInputs.clear();
				for(CEntity *pEntity = m_pWorld->FindFirst(CGameWorld::ENTTYPE_CHARACTER); pEntity;)
				{
					CEntity *pNext = pEntity->TypeNext();
					if(static_cast<CCharacter *>(pEntity)->GetCid() != m_LocalId)
						delete pEntity;
					pEntity = pNext;
				}
				if(!pSnapshot->Capture(*m_pWorld))
					return false;
			}
			CCharacter *pCharacter = m_pWorld->GetCharacterById(m_LocalId);
			if(!pCharacter)
				return false;
			CNetObj_PlayerInput Template = pCharacter->GetLatestInput();
			Template.m_Fire = (Template.m_Fire + (Template.m_Fire & 1)) & 0x3f;
			Template.m_WantedWeapon = 0;
			Template.m_PlayerFlags = PLAYERFLAG_PLAYING;
			m_Root = Allocate();
			SNode &Node = m_vNodes[m_Root];
			Node.m_State = CharacterState(*pCharacter);
			Node.m_Freeze = pCharacter->m_FreezeTime;
			Node.m_Grounded = pCharacter->IsGrounded();
			Node.m_Input = Template;
			Node.m_Input.m_Direction = 0;
			Node.m_Input.m_Jump = 0;
			Node.m_Input.m_Hook = 0;
			Node.m_Input.m_TargetX = 0;
			Node.m_Input.m_TargetY = -1;
			m_pModel = std::move(pSnapshot);
			m_ModelBytes = m_pModel->MemoryUsage();
			m_RootReserve = m_pModel->MemoryUsageComparedTo(*m_pModel) + 1024;
			m_ScratchBytes = m_pWorld->SimulationMemoryUsage();
			Node.m_pCheckpoint = std::make_unique<CRtPfSimulationSnapshot>();
			if(!Node.m_pCheckpoint->Capture(*m_pWorld))
				return false;
			Node.m_CheckpointBytes = Node.m_pCheckpoint->MemoryUsageComparedTo(*m_pModel);
			m_CheckpointBytes = Node.m_CheckpointBytes;
			Node.m_PreferredDirection = PreferredDirection(Node);
			m_Target = m_Run.TargetPoint;
			m_TargetValid = m_Run.TargetValid;
			ResetGuide();
			Queue(m_Root, 0);
			return MemoryUsage() + m_RootReserve < (size_t)m_Run.RtMemoryMb * 1024 * 1024;
		}

		size_t MemoryUsage() const
		{
			// Include the scratch world, allocator overhead, both queue indexes,
			// and a publication/replay reserve. Unchanged map storage is charged
			// once; detached branch layers are conservatively charged separately.
			return m_ModelBytes + m_CheckpointBytes +
			       m_vNodes.size() * 16 + m_LiveNodes * (sizeof(SNode) + 32) +
			       m_Age.size() * (sizeof(SEntry) + 96) + m_vFree.capacity() * sizeof(int) +
			       m_vGuide.capacity() * sizeof(float) + m_GuideOpen.size() * (sizeof(int) + 1) +
			       m_vExternalInputs.capacity() * sizeof(CBotNet::SRtPfExternalInput) +
			       m_ScratchBytes + 1024 * 1024;
		}

		int Root() const { return m_Root; }
		int RootTick() const { return m_Root >= 0 ? m_StartTick + Depth(m_Root) : -1; }
		int Depth(int Id) const { return m_vNodes[Id].m_Depth; }
		int Parent(int Id) const { return m_vNodes[Id].m_Parent; }
		int Candidate() const { return m_Goal >= 0 ? m_Goal : m_Best; }
		bool Solved() const { return m_Goal >= 0; }
		bool Failed() const { return m_Failed; }
		bool IsGoalNode(int Id) const { return IsGoal(m_vNodes[Id].m_State.Pos); }
		const CBotNet::PfAState &State(int Id) const { return m_vNodes[Id].m_State; }
		const CNetObj_PlayerInput &Input(int Id) const { return m_vNodes[Id].m_Input; }
		int Freeze(int Id) const { return m_vNodes[Id].m_Freeze; }
		bool BusyMoving() const { return m_PendingRoot >= 0 || m_Job.m_MoveRoot || m_Job.m_FollowInput; }
		void SetPublished(int Id, bool Published) { m_vNodes[Id].m_Published = Published; }
		void PinPlan(int Id) { m_Pinned = Id; }

		void MoveRoot(int Id)
		{
			if(Id != m_Root && Reachable(Id))
				m_PendingRoot = Id;
		}

		// Follow exactly one executed input, then checkpoint and detach its child.
		// A false return leaves an existing root move/follow untouched. All physics
		// and checkpoint work stays in Step so callers retain their slice deadline.
		bool BeginFollowInput(const CNetObj_PlayerInput &Input)
		{
			if(m_Failed || m_Root < 0 || BusyMoving())
				return false;
			FinishJob(true);
			const int Existing = FindChild(m_Root, Input);
			if(Existing >= 0)
				MoveRoot(Existing);
			else
			{
				m_Job.m_Origin = m_Root;
				m_Job.m_Current = m_Root;
				m_Job.m_Input = Input;
				m_Job.m_FollowInput = true;
			}
			return true;
		}

		bool UpdateTarget()
		{
			if(m_TargetValid == m_Run.TargetValid && m_Target == m_Run.TargetPoint)
				return false;
			m_Target = m_Run.TargetPoint;
			m_TargetValid = m_Run.TargetValid;
			m_Best = -1;
			m_Goal = -1;
			m_RekeyCursor = 0;
			m_Rekey = true;
			ResetGuide();
			return true;
		}

		// One bounded unit: queue maintenance, one checkpoint operation, or one
		// physical tick. The caller checks the deadline between all such units.
		void Step()
		{
			if(m_Failed)
				return;
			GuideStep();
			const size_t Limit = (size_t)m_Run.RtMemoryMb * 1024 * 1024;
			const size_t NodeBytes = sizeof(SNode) + 32 + (m_vFree.empty() ? 16 : 0);
			const bool Pressure = MemoryUsage() + m_RootReserve + NodeBytes + 256 >= Limit ||
					      (m_Run.NodeBudget > 0 && m_LiveNodes >= m_Run.NodeBudget);
			CollectOne(Pressure);
			if(m_Rekey && m_RekeyCursor < m_vNodes.size())
			{
				const int Id = (int)m_RekeyCursor++;
				if(Reachable(Id))
				{
					SNode &Node = m_vNodes[Id];
					const int QueueId = Node.m_Queue;
					Unqueue(Id);
					Node.m_H = Heuristic(Node.m_State.Pos);
					if(Id != m_Job.m_Origin)
						Queue(Id, QueueId >= 0 ? QueueId : 1);
					Consider(Id);
				}
				if(m_RekeyCursor == m_vNodes.size())
					m_Rekey = false;
			}
			if(m_PendingRoot >= 0)
			{
				FinishJob(true);
				m_Job.m_Current = m_PendingRoot;
				m_Job.m_Origin = m_PendingRoot;
				m_Job.m_MoveRoot = true;
				m_PendingRoot = -1;
			}
			if(m_Job.m_Current < 0)
			{
				static constexpr double s_aShare[] = {0.6, 0.3, 0.1};
				int Service = -1;
				for(int I = 0; I < 3; ++I)
				{
					const bool Empty = I < 2 ? m_aOpen[I].empty() : m_Age.empty();
					if(!Empty && (Service < 0 || m_aService[I] / s_aShare[I] < m_aService[Service] / s_aShare[Service]))
						Service = I;
				}
				if(Service < 0 || Pressure)
					return;
				const int Id = Service == 2 ? m_Age.front() : m_aOpen[Service].begin()->m_Id;
				Unqueue(Id);
				if(!Reachable(Id))
					return;
				SNode &Node = m_vNodes[Id];
				if(IsGoal(Node.m_State.Pos))
				{
					Consider(Id);
					return;
				}
				m_Job.m_Origin = Id;
				m_Job.m_Current = Id;
				m_Job.m_Queue = Service;
				m_Job.m_ActionOrdinal = Node.m_Cursor;
				m_Job.m_Input = Action(Node);
				++Node.m_Cursor;
			}
			const auto Started = TClock::now();
			const int Service = m_Job.m_Queue;
			StepJob(Pressure, Limit);
			m_aService[Service] += std::chrono::duration<double>(TClock::now() - Started).count();
		}

	private:
		bool GuideWalkable(int X, int Y) const
		{
			const int Index = Y * m_Run.MapWidth + X;
			const CCollision *pCollision = m_pWorld->Collision();
			const int Tile = pCollision->GetTileIndex(Index);
			const int Front = pCollision->GetFrontTileIndex(Index);
			return (!m_Run.pForbiddenGrid || !m_Run.pForbiddenGrid[Index]) &&
			       Tile != TILE_SOLID && Tile != TILE_NOHOOK && Front != TILE_SOLID && Front != TILE_NOHOOK &&
			       Tile != TILE_DEATH && Front != TILE_DEATH && (m_Run.FreezeSupport || (Tile != TILE_FREEZE && Tile != TILE_DFREEZE && Tile != TILE_LFREEZE && Front != TILE_FREEZE && Front != TILE_DFREEZE && Front != TILE_LFREEZE));
		}

		void ResetGuide()
		{
			m_GuideOpen.clear();
			m_GuideComplete = false;
			if(!m_Run.TargetValid)
			{
				m_vGuide.clear();
				return;
			}
			const int W = m_Run.MapWidth;
			const int H = m_Run.MapHeight;
			m_vGuide.assign((size_t)W * H, 1e18f);
			const float Radius = m_Run.GoalRadius;
			const vec2 Target = m_Run.TargetPoint;
			for(int Y = pf_clamp((int)floorf((Target.y - Radius) / 32), 0, H - 1);
				Y <= pf_clamp((int)floorf((Target.y + Radius) / 32), 0, H - 1); ++Y)
				for(int X = pf_clamp((int)floorf((Target.x - Radius) / 32), 0, W - 1);
					X <= pf_clamp((int)floorf((Target.x + Radius) / 32), 0, W - 1); ++X)
				{
					const vec2 Nearest(std::clamp(Target.x, X * 32.0f, (X + 1) * 32.0f),
						std::clamp(Target.y, Y * 32.0f, (Y + 1) * 32.0f));
					if(distance(Nearest, Target) <= Radius && GuideWalkable(X, Y))
					{
						m_vGuide[Y * W + X] = 0;
						m_GuideOpen.push_back(Y * W + X);
					}
				}
		}

		void GuideStep()
		{
			if(m_vGuide.empty() || m_GuideComplete)
				return;
			for(int Work = 0; Work < 8 && !m_GuideOpen.empty(); ++Work)
			{
				const int Index = m_GuideOpen.front();
				m_GuideOpen.pop_front();
				const int X = Index % m_Run.MapWidth;
				const int Y = Index / m_Run.MapWidth;
				const int aDx[] = {-1, 1, 0, 0};
				const int aDy[] = {0, 0, -1, 1};
				for(int D = 0; D < 4; ++D)
				{
					const int Nx = X + aDx[D];
					const int Ny = Y + aDy[D];
					if(Nx < 0 || Ny < 0 || Nx >= m_Run.MapWidth || Ny >= m_Run.MapHeight)
						continue;
					const int Next = Ny * m_Run.MapWidth + Nx;
					if(m_vGuide[Next] >= 1e17f && GuideWalkable(Nx, Ny))
					{
						m_vGuide[Next] = m_vGuide[Index] + 1;
						m_GuideOpen.push_back(Next);
					}
				}
			}
			if(m_GuideOpen.empty())
			{
				m_GuideComplete = true;
				m_Rekey = true;
				m_RekeyCursor = 0;
			}
		}

		void FinishTraceStep(int Parent)
		{
			if(m_Job.m_FollowInput)
			{
				const int Id = m_Job.m_Current;
				FinishJob();
				MoveRoot(Id);
				return;
			}
			const SNode &From = m_vNodes[Parent];
			const SNode &To = m_vNodes[m_Job.m_Current];
			if(m_Job.m_Held >= m_Run.ChunkSize || IsGoal(To.m_State.Pos) ||
				From.m_State.HookState != To.m_State.HookState || From.m_Grounded != To.m_Grounded ||
				From.m_Freeze != To.m_Freeze || (!From.m_Wall && To.m_Wall))
				FinishJob();
		}

		void StepJob(bool Pressure, size_t Limit)
		{
			// A forced missing edge must finish or fail, never spin under pressure.
			// Cached follows allocate no node and can still move at the node cap.
			if((m_Job.m_FollowInput && Pressure) || (m_Job.m_MoveRoot && MemoryUsage() >= Limit))
			{
				FailJob();
				return;
			}
			// Cached edges need no restore at all until the first missing tick.
			if(!m_Job.m_MoveRoot)
			{
				const int Parent = m_Job.m_Current;
				const int Existing = FindChild(Parent, m_Job.m_Input);
				if(Existing >= 0)
				{
					m_Job.m_Current = Existing;
					++m_Job.m_Held;
					m_Job.m_Restored = false;
					FinishTraceStep(Parent);
					return;
				}
			}
			if(!m_Job.m_Restored)
			{
				if(!StartRestore(m_Job.m_Current))
					FailJob();
				return;
			}
			if(m_Job.m_RestoreCursor >= 0)
			{
				const int Id = m_Job.m_vReplay[m_Job.m_RestoreCursor--];
				if(!Tick(m_vNodes[Id].m_Input))
					FailJob();
				return;
			}
			if(m_Job.m_MoveRoot)
			{
				const int Id = m_Job.m_Current;
				SNode &Node = m_vNodes[Id];
				if(!Node.m_pCheckpoint)
				{
					auto pCheckpoint = std::make_unique<CRtPfSimulationSnapshot>();
					if(!pCheckpoint->Capture(*m_pWorld))
					{
						FailJob();
						return;
					}
					Node.m_CheckpointBytes = pCheckpoint->MemoryUsageComparedTo(*m_pModel);
					if(MemoryUsage() + Node.m_CheckpointBytes >= Limit)
					{
						Node.m_CheckpointBytes = 0;
						FailJob();
						return;
					}
					m_RootReserve = std::max(m_RootReserve, Node.m_CheckpointBytes + 1024);
					m_CheckpointBytes += Node.m_CheckpointBytes;
					Node.m_pCheckpoint = std::move(pCheckpoint);
				}
				// Detach only after the new root has its own exact checkpoint.
				if(Node.m_Parent >= 0)
				{
					int *pLink = &m_vNodes[Node.m_Parent].m_FirstChild;
					while(*pLink >= 0 && *pLink != Id)
						pLink = &m_vNodes[*pLink].m_NextSibling;
					if(*pLink == Id)
						*pLink = Node.m_NextSibling;
				}
				Node.m_Parent = -1;
				Node.m_NextSibling = -1;
				m_Root = Id;
				const int PreviousBest = m_Best;
				m_Best = -1;
				if(Reachable(PreviousBest))
					Consider(PreviousBest);
				if(!Reachable(m_Goal))
					m_Goal = -1;
				m_Rekey = true;
				m_RekeyCursor = 0;
				FinishJob();
				return;
			}
			if(Pressure)
			{
				FinishJob(true);
				return;
			}
			const int Parent = m_Job.m_Current;
			{
				if(!Tick(m_Job.m_Input))
				{
					if(m_Job.m_FollowInput)
						FailJob();
					else
						FinishJob();
					return;
				}
				const size_t NodeBytes = sizeof(SNode) + 32 + (m_vFree.empty() ? 16 : 0);
				if(m_Job.m_FollowInput && (MemoryUsage() + m_RootReserve + NodeBytes + 256 >= Limit ||
								  (m_Run.NodeBudget > 0 && m_LiveNodes >= m_Run.NodeBudget)))
				{
					FailJob();
					return;
				}
				const int Depth = m_vNodes[Parent].m_Depth + 1;
				std::unique_ptr<CRtPfSimulationSnapshot> pCheckpoint;
				// Forced edges immediately move the root; that job captures the full
				// checkpoint in a separate Step rather than adding it to this tick.
				if(!m_Job.m_FollowInput && Depth % CHECKPOINT_INTERVAL == 0)
				{
					pCheckpoint = std::make_unique<CRtPfSimulationSnapshot>();
					if(!pCheckpoint->Capture(*m_pWorld) ||
						MemoryUsage() + m_RootReserve + pCheckpoint->MemoryUsageComparedTo(*m_pModel) + sizeof(SNode) + 320 > Limit)
					{
						FinishJob(true);
						return;
					}
				}
				CCharacter *pCharacter = m_pWorld->GetCharacterById(m_LocalId);
				const int Id = Allocate();
				SNode &Node = m_vNodes[Id];
				Node.m_Parent = Parent;
				Node.m_NextSibling = m_vNodes[Parent].m_FirstChild;
				m_vNodes[Parent].m_FirstChild = Id;
				Node.m_State = CharacterState(*pCharacter);
				Node.m_PreferredDirection = PreferredDirection(Node);
				Node.m_Input = m_Job.m_Input;
				Node.m_Depth = Depth;
				Node.m_Freeze = pCharacter->m_FreezeTime;
				Node.m_Grounded = pCharacter->IsGrounded();
				Node.m_Wall = pCharacter->Core()->m_Colliding != 0;
				Node.m_Changes = m_vNodes[Parent].m_Changes + !SameControl(Node.m_Input, m_vNodes[Parent].m_Input);
				Node.m_pCheckpoint = std::move(pCheckpoint);
				if(Node.m_pCheckpoint)
				{
					Node.m_CheckpointBytes = Node.m_pCheckpoint->MemoryUsageComparedTo(*m_pModel);
					m_CheckpointBytes += Node.m_CheckpointBytes;
				}
				Queue(Id, 1); // Intermediate ticks are available for later refinement.
				Consider(Id);
				m_Job.m_Current = Id;
				++m_Job.m_Held;
			}
			FinishTraceStep(Parent);
		}
	};
} // namespace

void CBotNet::RtPfIncrementalWorker()
{
	auto &Run = m_RtPfAStar.Run;
	std::unique_ptr<CIncrementalSearch> pSearch;
	std::vector<int> vPublished;
	int PublishedOffset = 0;
	std::vector<int> vReverse;
	int PlanCursor = -1;
	int PlanRoot = -1;
	int ChargedTick = -1;
	uint64_t Epoch = 0;
	int StartupApplied = 0;
	bool FollowingStartup = false;
	auto NextSlice = TClock::now();
	while(!m_RtPfThreadCancel.load(std::memory_order_relaxed))
	{
		if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
		{
			std::unique_ptr<CRtPfSimulationSnapshot> pSnapshot;
			std::vector<SRtPfExternalInput> vExternalInputs;
			int Tick;
			{
				std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
				pSnapshot = std::move(m_RtPfAStar.PendingIncrementalSnapshot);
				vExternalInputs = std::move(m_RtPfAStar.PendingIncrementalInputs);
				Tick = m_RtPfAnchorTick;
				Epoch = m_RtPfEpoch;
				Run.TargetPoint = m_RtPfTargetPoint;
				Run.TargetValid = m_RtPfRunMode != 0 && m_RtPfTargetValid;
				m_RtPfRebuildPending.store(false, std::memory_order_relaxed);
			}
			pSearch = std::make_unique<CIncrementalSearch>(Run, m_RtPfLocalID, Tick, std::move(vExternalInputs));
			if(!pSearch->Init(std::move(pSnapshot)))
			{
				dbg_msg("rtpathfinder", "incremental: cannot restore the simulation snapshot");
				break;
			}
			vPublished.assign(1, pSearch->Root());
			pSearch->SetPublished(pSearch->Root(), true);
			PublishedOffset = 0;
			vReverse.clear();
			PlanCursor = PlanRoot = -1;
			ChargedTick = -1;
			StartupApplied = 0;
			FollowingStartup = false;
			NextSlice = TClock::now();
		}
		if(!pSearch)
			break;
		const int WorkTick = m_RtPfWorkTick.load(std::memory_order_relaxed);
		const auto Now = TClock::now();
		if(Run.RtBudgetMs > 0 && (WorkTick == ChargedTick || Now < NextSlice))
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
			continue;
		}
		ChargedTick = WorkTick;
		NextSlice = Now + std::chrono::milliseconds(20);
		const auto Deadline = Now + std::chrono::microseconds(Run.RtBudgetMs > 0 ?
									      std::max(100, Run.RtBudgetMs * 1000 * Run.RtPerformance / 100) :
									      20000);
		do
		{
			if(m_RtPfThreadCancel.load(std::memory_order_relaxed) || m_RtPfRebuildPending.load(std::memory_order_relaxed))
				break;
			int Played;
			int End;
			bool OutputPending;
			bool Ready;
			bool AnchorPosted;
			uint64_t CurrentEpoch;
			int StartupCount;
			CNetObj_PlayerInput StartupInput{};
			{
				std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
				Played = m_RtPfPlayIdx;
				End = (int)m_RtPfInputs.size();
				OutputPending = m_RtPfOutValid;
				Ready = m_RtPfReady;
				AnchorPosted = m_RtPfAnchorPosted;
				CurrentEpoch = m_RtPfEpoch;
				StartupCount = (int)m_RtPfStartupInputs.size();
				if(StartupApplied < StartupCount)
					StartupInput = m_RtPfStartupInputs[StartupApplied];
				Run.TargetPoint = m_RtPfTargetPoint;
				Run.TargetValid = m_RtPfRunMode != 0 && m_RtPfTargetValid;
			}
			if(CurrentEpoch != Epoch || (!Ready && !AnchorPosted))
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				break;
			}
			if(pSearch->UpdateTarget())
			{
				vReverse.clear();
				PlanCursor = PlanRoot = -1;
				pSearch->PinPlan(-1);
				m_RtPfSearchDone.store(false, std::memory_order_relaxed);
			}
			if(m_RtPfRunMode != 0 && !Run.TargetValid)
			{
				std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
				if(Epoch == m_RtPfEpoch && !m_RtPfTargetValid)
					m_RtPfSearchDone.store(true, std::memory_order_relaxed);
				break;
			}
			if(!Ready && (FollowingStartup || StartupApplied < StartupCount))
			{
				if(!FollowingStartup)
				{
					vReverse.clear();
					PlanCursor = PlanRoot = -1;
					pSearch->PinPlan(-1);
					for(int Id : vPublished)
						pSearch->SetPublished(Id, false);
					vPublished.clear();
					if(!pSearch->BeginFollowInput(StartupInput))
					{
						m_RtPfFreshRootRequested.store(true, std::memory_order_relaxed);
						break;
					}
					FollowingStartup = true;
				}
				pSearch->Step();
				if(pSearch->Failed())
				{
					m_RtPfFreshRootRequested.store(true, std::memory_order_relaxed);
					break;
				}
				if(!pSearch->BusyMoving())
				{
					++StartupApplied;
					if(pSearch->Depth(pSearch->Root()) != StartupApplied)
					{
						m_RtPfFreshRootRequested.store(true, std::memory_order_relaxed);
						break;
					}
					FollowingStartup = false;
					vPublished.assign(1, pSearch->Root());
					pSearch->SetPublished(pSearch->Root(), true);
					PublishedOffset = StartupApplied;
				}
				continue;
			}
			const int LockEnd = std::min(End, Played + Run.RtCommitTicks);
			if(Ready && !OutputPending && !pSearch->BusyMoving() && LockEnd > pSearch->Depth(pSearch->Root()) &&
				LockEnd >= PublishedOffset && LockEnd - PublishedOffset < (int)vPublished.size())
			{
				pSearch->MoveRoot(vPublished[LockEnd - PublishedOffset]);
				vReverse.clear();
				PlanCursor = PlanRoot = -1;
				pSearch->PinPlan(-1);
			}
			pSearch->Step();
			if(pSearch->Failed())
			{
				m_RtPfFreshRootRequested.store(true, std::memory_order_relaxed);
				break;
			}
			if(pSearch->BusyMoving())
				continue;
			const int Root = pSearch->Root();
			const int RootDepth = pSearch->Depth(Root);
			if(RootDepth > PublishedOffset)
			{
				const int Remove = std::min(RootDepth - PublishedOffset, (int)vPublished.size() - 1);
				for(int I = 0; I < Remove; ++I)
					pSearch->SetPublished(vPublished[I], false);
				vPublished.erase(vPublished.begin(), vPublished.begin() + Remove);
				PublishedOffset += Remove;
			}
			const int Candidate = pSearch->Candidate();
			if(Candidate < 0)
				continue;
			if(PlanRoot != Root || (PlanCursor < 0 && vReverse.empty()))
			{
				vReverse.clear();
				PlanRoot = Root;
				PlanCursor = Candidate;
				pSearch->PinPlan(Candidate);
			}
			if(PlanCursor >= 0)
			{
				vReverse.push_back(PlanCursor);
				PlanCursor = PlanCursor == Root ? -1 : pSearch->Parent(PlanCursor);
				continue;
			}
			const int Offset = pSearch->Depth(Root);
			std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
			if(Epoch != m_RtPfEpoch || m_RtPfRebuildPending.load(std::memory_order_relaxed) ||
				m_RtPfOutValid || m_RtPfPlayIdx > Offset || Offset > (int)m_RtPfInputs.size())
				continue;
			if(Run.TargetPoint != m_RtPfTargetPoint || Run.TargetValid != (m_RtPfRunMode != 0 && m_RtPfTargetValid))
			{
				vReverse.clear();
				PlanCursor = PlanRoot = -1;
				pSearch->PinPlan(-1);
				m_RtPfSearchDone.store(false, std::memory_order_relaxed);
				continue;
			}
			if(!m_RtPfReady)
			{
				if(!m_RtPfAnchorPosted || StartupApplied != (int)m_RtPfStartupInputs.size() ||
					Offset != StartupApplied || m_RtPfPlayIdx != Offset || pSearch->RootTick() != m_RtPfAnchorTick + Offset)
					continue;
			}
			else if(Offset < std::min((int)m_RtPfInputs.size(), m_RtPfPlayIdx + Run.RtCommitTicks))
				continue;
			const int Limit = Run.LiveBufferLimit > 0 ? Run.LiveBufferLimit : 4096;
			const int Count = std::min((int)vReverse.size() - 1, m_RtPfPlayIdx + Limit - Offset);
			if(Count <= 0)
				continue;
			// A completed trie edge is already a continuous, exact simulation
			// from this checkpoint. Replacing a suffix needs no root replay.
			const int PreviousEnd = m_RtPfOutValid ? m_RtPfOutTruncateTo + (int)m_RtPfOutInputs.size() : (int)m_RtPfInputs.size();
			bool Changed = PreviousEnd != Offset + Count;
			for(int I = 0; !Changed && I < Count; ++I)
			{
				const int Id = vReverse[vReverse.size() - 2 - I];
				Changed = Offset + I + 1 < PublishedOffset || Offset + I + 1 - PublishedOffset >= (int)vPublished.size() ||
					  vPublished[Offset + I + 1 - PublishedOffset] != Id;
			}
			if(!Changed)
			{
				vReverse.clear();
				pSearch->PinPlan(-1);
				continue;
			}
			for(int Id : vPublished)
				pSearch->SetPublished(Id, false);
			vPublished.assign(1, Root);
			pSearch->SetPublished(Root, true);
			PublishedOffset = Offset;
			m_RtPfOutInputs.clear();
			m_RtPfOutPath.clear();
			m_RtPfOutSegs.clear();
			m_RtPfOutStates.clear();
			m_RtPfOutFreeze.clear();
			for(int I = 0; I < Count; ++I)
			{
				const int Id = vReverse[vReverse.size() - 2 - I];
				const PfAState &State = pSearch->State(Id);
				const PfAState &Previous = pSearch->State(vPublished.back());
				m_RtPfOutInputs.push_back(pSearch->Input(Id));
				m_RtPfOutPath.push_back(State.Pos);
				m_RtPfOutStates.push_back(State);
				m_RtPfOutFreeze.push_back(pSearch->Freeze(Id));
				if(State.HookState == HOOK_GRABBED && Previous.HookState != HOOK_GRABBED)
					m_RtPfOutSegs.push_back({State.Pos, State.HookPos, I});
				vPublished.push_back(Id);
				pSearch->SetPublished(Id, true);
			}
			m_RtPfOutTruncateTo = Offset;
			m_RtPfOutRoot = {Epoch, pSearch->RootTick(), Offset, pSearch->State(Root), pSearch->Freeze(Root)};
			m_RtPfOutValid = true;
			m_RtPfSearchDone.store(pSearch->IsGoalNode(vReverse.front()) && Count == (int)vReverse.size() - 1, std::memory_order_relaxed);
			m_RtPfPreviewPath.clear();
			m_RtPfPreviewPath.push_back(pSearch->State(Root).Pos);
			m_RtPfPreviewPath.insert(m_RtPfPreviewPath.end(), m_RtPfOutPath.begin(), m_RtPfOutPath.end());
			vReverse.clear();
			pSearch->PinPlan(-1);
		} while(TClock::now() < Deadline);
		if(pSearch->Failed() || m_RtPfFreshRootRequested.load(std::memory_order_relaxed))
		{
			dbg_msg("rtpathfinder", "incremental: checkpoint recovery requested");
			break;
		}
	}
	m_RtPfThreadRunning.store(false, std::memory_order_release);
}
