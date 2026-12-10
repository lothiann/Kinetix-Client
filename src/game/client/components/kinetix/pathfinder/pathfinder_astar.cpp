#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>
#include <engine/external/lz4/lz4.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <set>

// =========================================================
// PHYSICS A* — v1.56.245: time-optimal per-tick search.
//
// Uniform-cost A* over simulated character states. Each expansion
// simulates EVERY valid single-tick input (direction x jump, hook
// steering while attached, ray-validated hook-fire angles) through
// the real CCharacter physics (PfSimulateChunk) and pushes each
// surviving end state as a child. The previous candidate generators
// (RHEA evolution, chunk beam search) and the score/penalty ranking
// are gone: G is pure simulated ticks, pruning is done only by the
// BestG state dedup and the flow-field heuristic, so the first
// finish found is the fastest path the quantized state space can
// express instead of the best-scoring sample of one.
// =========================================================

// State dedup key: quantized position (2px), velocity (3px), hook state,
// hook tick, grounded, frozen time, jump flags, hook offset.
// Near-finish stall fallback: if the best H sits within this many heuristic
// ticks of a finish (flow field: tiles × 2, so 30 ticks ≈ 15 tiles) and has
// not improved for this many seconds, the search parks the open set and
// switches to a greedy walk from the lowest-H branch.
static constexpr float PF_A_STALL_H_TICKS = 30.0f;
static constexpr float PF_A_STALL_SECONDS = 10.0f;

static uint64_t PfAStarKey(const CBotNet::PfAState &core, int freezeTime, bool grounded)
{
	uint64_t h = 1469598103934665603ull;
	auto mix = [&h](uint64_t v) {
		h ^= v * 1099511628211ull;
		h ^= h >> 27;
	};
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf(core.Pos.x / 2.0f));
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf(core.Pos.y / 2.0f));
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf(core.Vel.x / 3.0f));
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf(core.Vel.y / 3.0f));
	mix((uint64_t)(core.HookState + 8));
	mix((uint64_t)(uint16_t)pf_max(0, core.HookTick));
	mix((uint64_t)(grounded ? 1u : 0u));
	mix((uint64_t)(uint16_t)pf_max(0, freezeTime / 2));
	mix((uint64_t)(uint8_t)(core.Jumped & 0xF));
	mix((uint64_t)(uint8_t)(core.JumpedTotal & 0xFF));
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf((core.HookPos.x - core.Pos.x) / 4.0f));
	mix((uint64_t)(uint16_t)(int16_t)(int)roundf((core.HookPos.y - core.Pos.y) / 4.0f));
	return h;
}

static inline bool PfAOpenLess(const CBotNet::KxPfOpenEnt &a, const CBotNet::KxPfOpenEnt &b)
{
	if(a.F != b.F)
		return a.F < b.F;
	return a.H < b.H;
}

// Open-set heap over (idx, F, H) entries — nodes are immutable after push,
// so the stored F/H never diverge and heap sifting never touches the node
// store (compressed segments stay untouched during sift).
static void PfAStarHeapPush(std::vector<CBotNet::KxPfOpenEnt> &heap, CBotNet::KxPfOpenEnt ent)
{
	heap.push_back(ent);
	int i = (int)heap.size() - 1;
	while(i > 0)
	{
		int parent = (i - 1) / 2;
		if(!PfAOpenLess(heap[i], heap[parent]))
			break;
		std::swap(heap[parent], heap[i]);
		i = parent;
	}
}

static CBotNet::KxPfOpenEnt PfAStarHeapPop(std::vector<CBotNet::KxPfOpenEnt> &heap)
{
	CBotNet::KxPfOpenEnt top = heap[0];
	heap[0] = heap.back();
	heap.pop_back();
	int n = (int)heap.size();
	int i = 0;
	while(true)
	{
		int l = 2 * i + 1, r = 2 * i + 2, s = i;
		if(l < n && PfAOpenLess(heap[l], heap[s]))
			s = l;
		if(r < n && PfAOpenLess(heap[r], heap[s]))
			s = r;
		if(s == i)
			break;
		std::swap(heap[s], heap[i]);
		i = s;
	}
	return top;
}

// =========================================================
// v6.15 segmented compressed node store. Nodes are immutable after
// push; every PF_NODE_SEG_SIZE nodes the worker deep-serializes the
// active tail into one LZ4 block (real maps push node arrays past GBs
// — compression keeps the same node budgets feasible). Serialization
// is explicit: the vectors inside AStarNode are copied by value, never
// memcpy'd as pointers.
// =========================================================
static void PfNodeSerAppend(std::vector<uint8_t> &vOut, const void *pData, size_t Size)
{
	const uint8_t *pSrc = (const uint8_t *)pData;
	vOut.insert(vOut.end(), pSrc, pSrc + Size);
}

static void PfNodeSerialize(std::vector<uint8_t> &vOut, const CBotNet::AStarNode &Node)
{
	CBotNet::KxPfNodeSer s;
	s.Core = Node.Core;
	s.FreezeTime = Node.FreezeTime;
	s.Grounded = Node.Grounded;
	s.G = Node.G;
	s.H = Node.H;
	s.F = Node.F;
	s.ParentIdx = Node.ParentIdx;
	s.PrimIdx = Node.PrimIdx;
	s.PrimTicks = Node.PrimTicks;
	s.TickOffset = Node.TickOffset;
	s.AimX = Node.AimX;
	s.AimY = Node.AimY;
	s.FreezeChainTicks = Node.FreezeChainTicks;
	s.ForbiddenChainTicks = Node.ForbiddenChainTicks;
	s.TrajCount = (int)Node.Traj.size();
	s.InputsCount = (int)Node.Inputs.size();
	s.SegsCount = (int)Node.HookSegs.size();
	PfNodeSerAppend(vOut, &s, sizeof(s));
	if(!Node.Traj.empty())
		PfNodeSerAppend(vOut, Node.Traj.data(), Node.Traj.size() * sizeof(vec2));
	if(!Node.Inputs.empty())
		PfNodeSerAppend(vOut, Node.Inputs.data(), Node.Inputs.size() * sizeof(CNetObj_PlayerInput));
	if(!Node.HookSegs.empty())
		PfNodeSerAppend(vOut, Node.HookSegs.data(), Node.HookSegs.size() * sizeof(PfHookSeg));
}

static bool PfNodeDeserializeAll(const uint8_t *pData, size_t Size, int NodeCount, std::vector<CBotNet::AStarNode> &vOut)
{
	vOut.clear();
	if(NodeCount <= 0)
		return NodeCount == 0;
	vOut.reserve((size_t)NodeCount);
	const uint8_t *p = pData;
	size_t Left = Size;
	auto Read = [&p, &Left](void *dst, size_t sz) -> bool {
		if(Left < sz)
			return false;
		memcpy(dst, p, sz);
		p += sz;
		Left -= sz;
		return true;
	};
	for(int i = 0; i < NodeCount; i++)
	{
		CBotNet::KxPfNodeSer s;
		if(!Read(&s, sizeof(s)))
			return false;
		CBotNet::AStarNode n;
		n.Core = s.Core;
		n.FreezeTime = s.FreezeTime;
		n.Grounded = s.Grounded;
		n.G = s.G;
		n.H = s.H;
		n.F = s.F;
		n.ParentIdx = s.ParentIdx;
		n.PrimIdx = s.PrimIdx;
		n.PrimTicks = s.PrimTicks;
		n.TickOffset = s.TickOffset;
		n.AimX = s.AimX;
		n.AimY = s.AimY;
		n.FreezeChainTicks = s.FreezeChainTicks;
		n.ForbiddenChainTicks = s.ForbiddenChainTicks;
		n.Traj.resize((size_t)s.TrajCount);
		n.Inputs.resize((size_t)s.InputsCount);
		n.HookSegs.resize((size_t)s.SegsCount);
		if(s.TrajCount && !Read(n.Traj.data(), (size_t)s.TrajCount * sizeof(vec2)))
			return false;
		if(s.InputsCount && !Read(n.Inputs.data(), (size_t)s.InputsCount * sizeof(CNetObj_PlayerInput)))
			return false;
		if(s.SegsCount && !Read(n.HookSegs.data(), (size_t)s.SegsCount * sizeof(PfHookSeg)))
			return false;
		vOut.push_back(std::move(n));
	}
	return true;
}

// Append a node to the active tail; returns its GLOBAL index (compacted
// segments stay addressable by the same index space). Worker-thread only.
int CBotNet::PfNodeAppend(PfAStarSearchState &Search, AStarNode &&Node)
{
	Search.m_Nodes.push_back(std::move(Node));
	return Search.m_SegTotal + (int)Search.m_Nodes.size() - 1;
}

int CBotNet::PfNodeAppend(AStarNode &&Node) { return PfNodeAppend(m_PfSearch, std::move(Node)); }

// Read any node by GLOBAL index. Tail reads are lock-free (the worker is
// the only mutator, and renderer tail reads hold m_PfDataMutex); compressed
// reads take m_PfSearch.m_SegMutex for the segment list + 2-slot decompressed LRU.
// Returns a copy — safe against cache eviction.
CBotNet::AStarNode CBotNet::PfNodeGet(PfAStarSearchState &Search, int Idx)
{
	const AStarNode DefaultNode{};
	if(Idx < 0 || Idx >= PfNodeTotal(Search))
		return DefaultNode;
	if(Idx >= Search.m_SegTotal)
		return Search.m_Nodes[Idx - Search.m_SegTotal];
	std::lock_guard<std::mutex> Lock(Search.m_SegMutex);
	for(int s = (int)Search.m_Segs.size() - 1; s >= 0; s--)
	{
		const KxPfNodeSeg &Seg = Search.m_Segs[s];
		if(Idx < Seg.BaseIdx || Idx >= Seg.BaseIdx + Seg.NodeCount)
			continue;
		KxPfNodeSegCache *pSlot = nullptr;
		for(auto &Slot : Search.m_SegCache)
		{
			if(Slot.SegIdx == s)
			{
				pSlot = &Slot;
				break;
			}
		}
		if(!pSlot)
		{
			pSlot = &Search.m_SegCache[Search.m_SegCacheClock++ % 2];
			std::vector<uint8_t> vRaw;
			vRaw.resize(Seg.RawSize);
			if(LZ4_decompress_safe((const char *)Seg.Data.data(), (char *)vRaw.data(),
				(int)Seg.Data.size(), (int)Seg.RawSize) < 0)
				return DefaultNode;
			if(!PfNodeDeserializeAll(vRaw.data(), vRaw.size(), Seg.NodeCount, pSlot->Nodes))
				return DefaultNode;
			pSlot->SegIdx = s;
		}
		return pSlot->Nodes[Idx - Seg.BaseIdx];
	}
	return DefaultNode;
}

CBotNet::AStarNode CBotNet::PfNodeGet(int Idx) { return PfNodeGet(m_PfSearch, Idx); }

// Compress the active tail into a new segment. Called on the worker thread
// when the tail reaches PF_NODE_SEG_SIZE. Serialization runs outside any
// lock (nodes are immutable and readers hold the corresponding data mutex);
// publishing the segment takes Search.m_SegMutex, freeing the tail DataMutex.
void CBotNet::PfCompactNodeSegment(PfAStarSearchState &Search, std::mutex &DataMutex)
{
	if(Search.m_Nodes.empty())
		return;
	const int Count = (int)Search.m_Nodes.size();
	std::vector<uint8_t> vRaw;
	vRaw.reserve(Search.m_Nodes.size() * sizeof(KxPfNodeSer) + 64);
	for(const AStarNode &Node : Search.m_Nodes)
		PfNodeSerialize(vRaw, Node);
	std::vector<uint8_t> vComp;
	vComp.resize(LZ4_compressBound((int)vRaw.size()));
	const int CompSize = LZ4_compress_default((const char *)vRaw.data(), (char *)vComp.data(),
		(int)vRaw.size(), (int)vComp.size());
	if(CompSize <= 0)
		return; // keep the tail active and retry on the next trigger
	vComp.resize((size_t)CompSize);
	KxPfNodeSeg Seg;
	Seg.BaseIdx = Search.m_SegTotal;
	Seg.NodeCount = Count;
	Seg.RawSize = vRaw.size();
	Seg.Data = std::move(vComp);
	const float RawMB = (float)Seg.RawSize / 1048576.0f;
	const float CompMB = (float)Seg.Data.size() / 1048576.0f;
	{
		std::lock_guard<std::mutex> SegLock(Search.m_SegMutex);
		Search.m_Segs.push_back(std::move(Seg));
		Search.m_SegTotal += Count;
	}
	// The serialized deep copy owns everything now; free the live tail.
	{
		std::lock_guard<std::mutex> DataLock(DataMutex);
		Search.m_Nodes.clear();
	}
	dbg_msg("pathfinder", "node compaction: %d nodes, %.1f MB -> %.1f MB (%d segments)",
		Count, RawMB, CompMB, (int)Search.m_Segs.size());
}

void CBotNet::PfCompactNodeSegment(PfAStarSearchState &Search) { PfCompactNodeSegment(Search, m_PfDataMutex); }

void CBotNet::PfCompactNodeSegment() { PfCompactNodeSegment(m_PfSearch); }

void CBotNet::PfNodeStoreReset(PfAStarSearchState &Search)
{
	{
		std::lock_guard<std::mutex> SegLock(Search.m_SegMutex);
		Search.m_Segs.clear();
		Search.m_Segs.shrink_to_fit();
		Search.m_SegTotal = 0;
		Search.m_SegCacheClock = 0;
		for(auto &Slot : Search.m_SegCache)
		{
			Slot.SegIdx = -1;
			Slot.Nodes.clear();
			Slot.Nodes.shrink_to_fit();
		}
	}
	std::vector<AStarNode>().swap(Search.m_Nodes);
	Search.m_HookCells.clear();
	Search.m_HookCellOrder.clear();
	Search.m_HookCellOrderHead = 0;
	Search.m_Open.clear();
	Search.m_BeamReserve.clear();
	Search.m_BestG.Clear();
	Search.m_Greedy = false;
	Search.m_GreedyTried = false;
	Search.m_OpenBackup.clear();
	Search.m_GreedyG.Clear();
}

void CBotNet::PfNodeStoreReset() { PfNodeStoreReset(m_PfSearch); }

int PfEffortHookAngles()
{
	return (g_Config.m_KxPfEffort >= 2) ? 32 : 24;
}

static int PfEffortIndex()
{
	return g_Config.m_KxPfEffort < 0 ? 0 : (g_Config.m_KxPfEffort > 5 ? 5 : g_Config.m_KxPfEffort);
}

int PfEffortAStarWeight()
{
	if(g_Config.m_KxPfEffort == 6)
	{
		int v = g_Config.m_KxPfAStarWeight;
		return v < 100 ? 100 : (v > 2000 ? 2000 : v);
	}
	static const int s_aWeights[] = {200, 150, 130, 120, 110, 100};
	return s_aWeights[PfEffortIndex()];
}

bool PfEffortScoreDist() { return true; }
bool PfEffortScoreFlow() { return true; }
bool PfEffortFreezeSupport() { return g_Config.m_KxPfEffort == 6 ? g_Config.m_KxPfFreezeSupport != 0 : false; }
bool PfEffortFineDeath() { return true; }

static vec2 PfNearestFinishPos(const std::vector<vec2> &vFinishes, const vec2 &pos)
{
	vec2 best = vFinishes[0];
	float bestDist = 1e18f;
	for(const vec2 &fp : vFinishes)
	{
		float d = distance(fp, pos);
		if(d < bestDist)
		{
			bestDist = d;
			best = fp;
		}
	}
	return best;
}

// Goal test against ANY active finish tile — a candidate may legitimately
// reach a different finish than the one nearest to the run start.
static bool PfIsAtFinishPos(const std::vector<vec2> &vFinishes, const vec2 &pos)
{
	for(const vec2 &fp : vFinishes)
	{
		int tx = (int)floorf(fp.x / 32.0f);
		int ty = (int)floorf(fp.y / 32.0f);
		if(round_to_int(pos.x / 32.0f) == tx && round_to_int(pos.y / 32.0f) == ty)
			return true;
	}
	return false;
}

static bool PfAStarContextAtGoal(const CBotNet::PfAStarRunContext &Context, const vec2 &Pos)
{
	if(Context.ExactGoal)
		return distance(Pos, Context.ExactGoalPos) <= 1.0f;
	if(Context.TargetValid)
		return distance(Pos, Context.TargetPoint) <= Context.GoalRadius;
	if(Context.WholeFinishTile && Context.pGoalTiles)
	{
		const int X = (int)floorf(Pos.x / 32.0f);
		const int Y = (int)floorf(Pos.y / 32.0f);
		for(const vec2 &Finish : *Context.pGoalTiles)
		{
			if(X == (int)floorf(Finish.x / 32.0f) && Y == (int)floorf(Finish.y / 32.0f))
				return true;
		}
		return false;
	}
	return Context.pGoalTiles && PfIsAtFinishPos(*Context.pGoalTiles, Pos);
}

static vec2 PfAStarContextGoalPos(const CBotNet::PfAStarRunContext &Context, const vec2 &Pos)
{
	if(Context.ExactGoal)
		return Context.ExactGoalPos;
	if(Context.TargetValid)
		return Context.TargetPoint;
	if(!Context.pGoalTiles || Context.pGoalTiles->empty())
		return Pos;
	return PfNearestFinishPos(*Context.pGoalTiles, Pos);
}

static float PfAStarContextHeuristic(const CBotNet::PfAStarRunContext &Context, const vec2 &Pos)
{
	if(Context.TargetValid)
		return std::max(distance(Pos, Context.TargetPoint) - Context.GoalRadius, 0.0f) / 16.0f;
	if(Context.pFlowField && Context.MapWidth > 0 && Context.MapHeight > 0)
	{
		const int Tx = pf_clamp((int)(Pos.x / 32.0f), 0, Context.MapWidth - 1);
		const int Ty = pf_clamp((int)(Pos.y / 32.0f), 0, Context.MapHeight - 1);
		const float Field = Context.pFlowField[Ty * Context.MapWidth + Tx];
		if(Field < 1e17f)
			return Field * 2.0f;
	}
	return distance(Pos, PfAStarContextGoalPos(Context, Pos)) / 16.0f;
}

static float PfAStarContextPriority(const CBotNet::PfAStarRunContext &Context, const CBotNet::AStarNode &Node, float Weight)
{
	const float F = Node.G + Weight * Node.H;
	if(!Context.pGridPathDistance || Node.H <= 0.0f)
		return F;

	// MFF A* Grid (Sosvald & Gemrot): favor the coarse path without pruning
	// departures from it. Keep G as simulated ticks and H as goal progress.
	const int X = pf_clamp((int)(Node.Core.Pos.x / 32.0f), 0, Context.MapWidth - 1);
	const int Y = pf_clamp((int)(Node.Core.Pos.y / 32.0f), 0, Context.MapHeight - 1);
	const int Excess = Context.pGridPathDistance[Y * Context.MapWidth + X] - CBotNet::PfAStarRunContext::GRID_PATH_TOLERANCE;
	return Excess > 0 ? F + 5.0f + 5.0f * Excess : F;
}

static int PfAStarContextBeamWidth(const CBotNet::PfAStarRunContext &Context)
{
	if(Context.Effort == 6)
		return pf_clamp(Context.BeamWidth, 8, 4096);
	static const int s_aWidths[] = {2048, 2048, 4096, 4096, 4096, 4096};
	return s_aWidths[pf_clamp(Context.Effort, 0, 5)];
}

static int PfAStarContextWeight(const CBotNet::PfAStarRunContext &Context)
{
	if(Context.Effort == 6)
		return pf_clamp(Context.Weight, 100, 2000);
	static const int s_aWeights[] = {200, 150, 130, 120, 110, 100};
	return s_aWeights[pf_clamp(Context.Effort, 0, 5)];
}

// v6.18: TAS dummy preparation needs a unit-exact start position, not just a
// finish tile. These two wrappers keep the normal Pathfinder behaviour intact
// and only switch to the exact goal while m_PfUseExactGoal is set.
bool CBotNet::PfAtGoal(const vec2 &Pos) const
{
	if(m_PfUseExactGoal)
		return distance(Pos, m_PfExactGoal) <= 1.0f;
	return PfIsAtFinishPos(PfActiveFinishTiles(), Pos);
}

vec2 CBotNet::PfGoalPos(const std::vector<vec2> &vFinishes, const vec2 &Pos) const
{
	return m_PfUseExactGoal ? m_PfExactGoal : PfNearestFinishPos(vFinishes, Pos);
}

float CBotNet::PfAStarHeuristic(const vec2 &pos, const vec2 &endPos)
{
	// Wall-aware flow-field distance (tiles × ~2 ticks) when available,
	// otherwise straight-line air distance. The fallback keeps the search
	// directed even where the grid BFS cannot reach the position (jump gaps,
	// regions sealed by forbidden zones) instead of degenerating into blind
	// Dijkstra that burns the whole node budget.
	if(m_PfFlowField && m_MapWidth > 0 && m_MapHeight > 0)
	{
		int tx = pf_clamp((int)(pos.x / 32.0f), 0, m_MapWidth - 1);
		int ty = pf_clamp((int)(pos.y / 32.0f), 0, m_MapHeight - 1);
		float fd = m_PfFlowField[ty * m_MapWidth + tx];
		if(fd < 1e17f)
			return fd * 2.0f;
	}
	return distance(pos, endPos) / 16.0f;
}

// Clone the base world and strip everything except the local character:
// other entities and players must not influence the simulation.
static void PfAStarSetupWorld(CGameWorld *pWorld, CGameWorld *pSrc, int LocalID)
{
	pWorld->CopyWorld(pSrc);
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

static CCharacter *PfSimWorldBot(CGameWorld *pSimWorld, CGameWorld *pBaseWorld, int LocalID)
{
	if(CCharacter *pBot = pSimWorld->GetCharacterById(LocalID))
		return pBot;
	CCharacter *pBase = pBaseWorld->GetCharacterById(LocalID);
	if(!pBase)
		return nullptr;
	if(CCharacter *pDead = (CCharacter *)pSimWorld->FindFirst(CGameWorld::ENTTYPE_CHARACTER))
		delete pDead;
	CCharacter *pCopy = new CCharacter(*pBase);
	pCopy->m_pParent = pBase;
	pBase->m_pChild = pCopy;
	pSimWorld->InsertEntity(pCopy);
	return pCopy;
}

static int PfBuildTickCandidates(const CBotNet::PfAState &core, CCollision *pColl, float hookLength, const PfHookTargets *pTargets,
	CNetObj_PlayerInput aOut[128], int aCodes[128])
{
	int n = 0;
	static const int aDirs[] = {-1, 0, 1};
	auto add = [&](int dir, int jump, int hook, int tx, int ty) {
		if(n >= 128)
			return;
		if(aCodes)
			aCodes[n] = (2 + dir) | (jump << 2) | (hook << 3);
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
	const bool hookIdle = (core.HookState == HOOK_IDLE);
	const bool hookActive = (core.HookState == HOOK_FLYING || core.HookState == HOOK_GRABBED);
	if(hookActive)
	{
		int tx = (int)(core.HookPos.x - core.Pos.x);
		int ty = (int)(core.HookPos.y - core.Pos.y);
		for(int d = 0; d < 3; d++)
		{
			for(int j = 0; j < 2; j++)
				add(aDirs[d], j, 1, tx, ty);
		}
	}
	// Dynamic hook targets: aim at the cached segment hit coordinates, not
	// at a fan angle. A segment contributes candidates only while its ray
	// still lands on the same tile (validated by the caller's cache pass).
	if(hookIdle && pTargets)
	{
		for(int s = 0; s < 36; s++)
		{
			const PfHookTarget &t = pTargets->aSeg[s];
			if(!t.Valid)
				continue;
			const vec2 Aim = t.AimPos - core.Pos;
			const float d2 = Aim.x * Aim.x + Aim.y * Aim.y;
			if(d2 < 24.0f * 24.0f || d2 > hookLength * hookLength)
				continue;
			for(int d = 0; d < 3; d++)
				add(aDirs[d], 0, 2, (int)Aim.x, (int)Aim.y);
		}
	}
	return n;
}

// Per-cell dynamic hook target cache (built on the first node in a 64px
// cell, then re-validated segment by segment on every use: a live target
// must still land on its stored tile; dead or empty segments are re-scanned
// with 3 probes, empty ones only after the cache origin moved 8px+ so a
// stationary node does not burn 36 raycasts per expansion into the sky).
const PfHookTargets *CBotNet::PfAStarHookTargetsFor(PfAStarSearchState &Search, const PfAState &core, CCollision *pColl, float hookLength)
{
	if(!pColl)
		return nullptr;
	const int CellX = (int)floorf(core.Pos.x / 64.0f);
	const int CellY = (int)floorf(core.Pos.y / 64.0f);
	const uint64_t Key = ((uint64_t)(uint32_t)CellX << 32) | (uint32_t)(uint32_t)CellY;
	auto it = Search.m_HookCells.find(Key);
	if(it == Search.m_HookCells.end())
	{
		constexpr size_t MAX_HOOK_CELLS = 2048;
		if(Search.m_HookCellOrder.size() - Search.m_HookCellOrderHead >= MAX_HOOK_CELLS)
		{
			Search.m_HookCells.erase(Search.m_HookCellOrder[Search.m_HookCellOrderHead]);
			Search.m_HookCellOrderHead++;
		}
		PfHookCell Cell;
		PfBuildHookTargets(pColl, core.Pos, hookLength, Cell.Targets);
		Search.m_HookCells[Key] = Cell;
		Search.m_HookCellOrder.push_back(Key);
		it = Search.m_HookCells.find(Key);
	}
	PfHookTargets &T = it->second.Targets;
	const bool RescanEmpty = distance(T.Origin, core.Pos) > 8.0f;
	for(int s = 0; s < 36; s++)
	{
		if(T.aSeg[s].Valid)
		{
			if(!PfHookTargetAlive(pColl, core.Pos, hookLength, T.aSeg[s]))
				PfRescanHookSeg(pColl, core.Pos, hookLength, s, T.aSeg[s]);
		}
		else if(RescanEmpty)
			PfRescanHookSeg(pColl, core.Pos, hookLength, s, T.aSeg[s]);
	}
	T.Origin = core.Pos;
	T.HookLength = hookLength;
	T.Built = true;
	return &T;
}

CBotNet::PfAStarRunContext CBotNet::PfMakeAStarRunContext()
{
	PfAStarRunContext Context;
	Context.pSearch = &m_PfSearch;
	Context.pBaseWorld = m_PfBaseWorld;
	Context.pSimWorld = m_PfSimWorld;
	Context.ppSimWorld = &m_PfSimWorld;
	Context.LocalID = m_PfLocalID;
	Context.RootCore.Pos = m_PfCurPos;
	Context.RootCore.Vel = m_PfCurVel;
	Context.RootCore.HookState = m_PfCurHookState;
	Context.RootCore.HookPos = m_PfCurHookPos;
	Context.RootCore.HookDir = m_PfCurHookDir;
	Context.RootCore.HookTick = m_PfCurHookTick;
	Context.RootCore.Jumped = m_PfCurJumped;
	if(m_PfBaseWorld)
	{
		if(CCharacter *pChar = m_PfBaseWorld->GetCharacterById(m_PfLocalID))
			Context.RootJumpedTotal = pChar->GetCore().m_JumpedTotal;
	}
	Context.RootFreeze = m_PfCurFreezeTime;
	Context.pGoalTiles = &PfActiveFinishTiles();
	Context.pFlowField = m_PfFlowField;
	Context.pForbiddenGrid = m_pForbiddenGrid;
	Context.pCustomFinishGrid = PfCustomFinishSimGrid();
	Context.MapWidth = m_MapWidth;
	Context.MapHeight = m_MapHeight;
	Context.ExactGoal = m_PfUseExactGoal;
	Context.ExactGoalPos = m_PfExactGoal;
	Context.Algorithm = 0;
	Context.Effort = g_Config.m_KxPfEffort;
	Context.Weight = g_Config.m_KxPfAStarWeight;
	Context.NodeBudget = g_Config.m_KxPfAStarNodeBudget;
	Context.HookAngles = PfEffortHookAngles();
	Context.FreezeSupport = PfEffortFreezeSupport() ? 1 : 0;
	Context.FastSim = g_Config.m_KxPfFastSim;
	Context.ChunkSize = m_PfUseExactGoal ? 8 : 1;
	Context.PolishPasses = m_PfUseExactGoal ? 2 : 0;
	Context.Threads = m_PfUseExactGoal ? 0 : pf_clamp(g_Config.m_KxPfThreads, 1, 32);
	Context.Performance = pf_clamp(g_Config.m_KxPfPerf, 1, 100);
	Context.GoalIdx = m_PfAGoalIdx;
	Context.pExpandCount = &m_PfAExpandCount;
	Context.pBestH = &m_PfABestH;
	Context.pRootH = &m_PfAHRoot;
	Context.pDataMutex = &m_PfDataMutex;
	Context.pCancel = &m_PfThreadCancel;
	Context.LegacyPreview = true;
	Context.SimStartTick = !m_PfUseExactGoal && m_PfBaseWorld ? m_PfBaseWorld->GameTick() : m_PfSimStartTick;
	return Context;
}

bool CBotNet::PfAStarInit()
{
	PfAStarRunContext Context = PfMakeAStarRunContext();
	const bool Success = PfAStarInit(Context);
	m_PfAGoalIdx = Context.GoalIdx;
	m_PfSimStartTick = Context.SimStartTick;
	if(Success)
	{
		m_PfARefined = false;
		m_PfARefinedInputs.clear();
		m_PfARefinedPath.clear();
		m_PfARefinedSegs.clear();
	}
	return Success;
}

bool CBotNet::PfAStarInit(PfAStarRunContext &Context)
{
	if(!Context.pBaseWorld)
		return false;
	if(!Context.pSearch || (!Context.ppSimWorld && !Context.ppOwnedSimWorld) ||
		!Context.pExpandCount || !Context.pBestH || !Context.pRootH ||
		!Context.pDataMutex || !Context.pGoalTiles)
		return false;
	int LocalID = Context.LocalID;
	if(LocalID < 0)
		return false;
	if(!Context.pBaseWorld->GetCharacterById(LocalID))
		return false;
	const std::vector<vec2> &vFinishes = *Context.pGoalTiles;
	if(vFinishes.empty() && !Context.TargetValid && !Context.ExactGoal)
		return false;

	if(Context.ppOwnedSimWorld)
	{
		Context.ppOwnedSimWorld->reset(new CGameWorld());
		Context.pSimWorld = Context.ppOwnedSimWorld->get();
	}
	else
	{
		delete *Context.ppSimWorld;
		*Context.ppSimWorld = new CGameWorld();
		Context.pSimWorld = *Context.ppSimWorld;
	}
	PfAStarSetupWorld(Context.pSimWorld, Context.pBaseWorld, LocalID);
	if(!Context.pSimWorld->Collision())
	{
		if(Context.ppOwnedSimWorld)
		{
			Context.ppOwnedSimWorld->reset();
			Context.pSimWorld = nullptr;
		}
		else
		{
			delete *Context.ppSimWorld;
			*Context.ppSimWorld = nullptr;
			Context.pSimWorld = nullptr;
		}
		return false;
	}
	if(!Context.ppOwnedSimWorld)
		Context.SimStartTick = Context.pSimWorld->GameTick();

	PfNodeStoreReset(*Context.pSearch);
	Context.pSearch->m_Nodes.reserve(4096);
	Context.pSearch->m_Open.reserve(4096);
	Context.pSearch->m_BeamReserve.reserve(4096);
	Context.pSearch->m_BestG.Reserve(1 << 14);
	Context.pSearch->m_Greedy = false;
	Context.pSearch->m_GreedyTried = false;
	Context.pSearch->m_OpenBackup.clear();
	Context.pSearch->m_GreedyG.Clear();
	Context.GoalIdx = -1;
	*Context.pExpandCount = 0;

	float W = PfAStarContextWeight(Context) / 100.0f;
if(W < 1.0f)
	W = 1.0f;
if(W > 20.0f)
	W = 20.0f;

	AStarNode root;
	root.Core.Pos = Context.RootCore.Pos;
	root.Core.Vel = Context.RootCore.Vel;
	root.Core.HookState = Context.RootCore.HookState;
	root.Core.HookPos = Context.RootCore.HookPos;
	root.Core.HookDir = Context.RootCore.HookDir;
	root.Core.HookTick = Context.RootCore.HookTick;
	root.Core.Jumped = Context.RootCore.Jumped;
	root.Core.JumpedTotal = Context.RootJumpedTotal;
	root.FreezeTime = Context.RootFreeze;
	CCollision *pColl = Context.pBaseWorld->Collision();
	root.Grounded = pColl ? pColl->IsOnGround(root.Core.Pos, CCharacterCore::PhysicalSize()) : false;
	root.G = 0.0f;
	root.H = PfAStarContextHeuristic(Context, root.Core.Pos);
	*Context.pRootH = root.H;
	Context.pBestH->store(root.H, std::memory_order_relaxed);
	root.F = PfAStarContextPriority(Context, root, W);
	root.ParentIdx = -1;
	root.PrimIdx = -1;
	root.PrimTicks = 0;
	root.TickOffset = 0;
	const float RootF = root.F;
	const float RootH = root.H;
	dbg_msg("pathfinder", "A* start: pos=(%.0f,%.0f) finishes=%d h=%.1f",
		root.Core.Pos.x, root.Core.Pos.y, (int)vFinishes.size(), RootH);
	Context.pSearch->m_BestG.Set(PfAStarKey(root.Core, root.FreezeTime, root.Grounded), 0.0f);
	{
		std::lock_guard<std::mutex> lock(*Context.pDataMutex);
		const int RootIdx = PfNodeAppend(*Context.pSearch, std::move(root));
		Context.pSearch->m_Open.push_back({RootIdx, RootF, RootH});
	}

	if(PfAStarContextAtGoal(Context, root.Core.Pos))
		Context.GoalIdx = 0;
	return true;
}

int CBotNet::PfAStarStep(PfAStarRunContext &Context)
{
	if(!Context.pSearch || !Context.pSimWorld || !Context.pBaseWorld ||
		!Context.pGoalTiles || !Context.pExpandCount || !Context.pBestH || !Context.pDataMutex)
		return -1;
	CGameWorld *pSimWorld = Context.pSimWorld;
	if(Context.pSearch->m_Open.empty())
	{
		if(Context.Algorithm == 1 && !Context.pSearch->m_BeamReserve.empty())
		{
			int cap = PfAStarContextBeamWidth(Context) * 4;
			std::sort(Context.pSearch->m_BeamReserve.begin(), Context.pSearch->m_BeamReserve.end(), PfAOpenLess);
			int take = (cap < (int)Context.pSearch->m_BeamReserve.size()) ? cap : (int)Context.pSearch->m_BeamReserve.size();
			std::lock_guard<std::mutex> lock((*Context.pDataMutex));
			for(int i = 0; i < take; i++)
				PfAStarHeapPush(Context.pSearch->m_Open, Context.pSearch->m_BeamReserve[i]);
			Context.pSearch->m_BeamReserve.erase(Context.pSearch->m_BeamReserve.begin(), Context.pSearch->m_BeamReserve.begin() + take);
			return 0;
		}
		dbg_msg("pathfinder", "A* exhausted: open set empty (no route to a finish tile — blocked by walls/forbidden zones?)");
		return -1;
	}

	int maxNodes = pf_clamp(Context.NodeBudget, 1000, 100000000);
	float W = PfAStarContextWeight(Context) / 100.0f;
if(W < 1.0f)
	W = 1.0f;
if(W > 20.0f)
	W = 20.0f;

	if(PfNodeTotal(*Context.pSearch) > maxNodes)
	{
		dbg_msg("pathfinder", "A* aborted: node budget exhausted (%d nodes)", PfNodeTotal(*Context.pSearch));
		return -1;
	}

	++*Context.pExpandCount;
	if(*Context.pExpandCount % 4096 == 0)
		dbg_msg("pathfinder", "A* progress: %d expansions, %d nodes, open=%zu",
			*Context.pExpandCount, PfNodeTotal(*Context.pSearch), Context.pSearch->m_Open.size());

	const std::vector<vec2> &vFinishes = *Context.pGoalTiles;
	if(vFinishes.empty() && !Context.TargetValid && !Context.ExactGoal)
		return -1;

	CBotNet::KxPfOpenEnt curEnt = PfAStarHeapPop(Context.pSearch->m_Open);
	int curIdx = curEnt.Idx;
	AStarNode cur = PfNodeGet(*Context.pSearch, curIdx);

	uint64_t curKey = PfAStarKey(cur.Core, cur.FreezeTime, cur.Grounded);
	const float *pCurG = Context.pSearch->m_Greedy ? Context.pSearch->m_GreedyG.Find(curKey) : Context.pSearch->m_BestG.Find(curKey);
	if(!pCurG || *pCurG < cur.G - 0.001f)
		return 0; // stale — a cheaper path to this state exists

	if(PfAStarContextAtGoal(Context, cur.Core.Pos))
	{
		if(!(Context.FreezeSupport != 0) && cur.FreezeChainTicks > 0)
			return 0;
		if(cur.ForbiddenChainTicks > 0)
			return 0;
		Context.GoalIdx = curIdx;
		return 1;
	}

	int LocalID = Context.LocalID;

	if(!pSimWorld)
		return 0;
	pSimWorld->m_Teams = Context.pBaseWorld->m_Teams;
	pSimWorld->m_Core.m_vSwitchers = Context.pBaseWorld->m_Core.m_vSwitchers;
	pSimWorld->m_PredictedEvents.clear();
	CCollision *pColl = pSimWorld->Collision();
	if(!pColl)
		return 0;

	int RootStartTick = Context.SimStartTick;

	// Shared child push. G is pure simulated ticks — nothing else leaks
	// into the cost. Dedup via BestG with a monotonic G keeps the search
	// loop-free; the open set does all the pruning.
	std::vector<AStarNode> vPending;
	auto fnPushChild = [&](const PfAState &endCore, int endFreezeTime,
		const std::vector<CNetObj_PlayerInput> &inputs, const std::vector<vec2> &traj,
		const std::vector<PfHookSeg> &hookSegs, int ticks, int chunkFreezeTicks, int chunkForbiddenTicks, int primIdx,
		int aimX, int aimY) -> bool
	{
		if(!(Context.FreezeSupport != 0) && cur.FreezeChainTicks + chunkFreezeTicks > 0)
			return false;
		if(cur.ForbiddenChainTicks + chunkForbiddenTicks > 0)
			return false;
		vec2 childPos = endCore.Pos;
		bool endGrounded = pColl->IsOnGround(childPos, CCharacterCore::PhysicalSize());
		uint64_t key = PfAStarKey(endCore, endFreezeTime, endGrounded);
		float newG = cur.G + (float)ticks;
		// Greedy walk dedups against its own visited map: plateau-fan states
		// already blocked by the global BestG are allowed again, otherwise
		// the walk would die on the first revisit of the stalled front.
		const float *pOldG = Context.pSearch->m_Greedy ? Context.pSearch->m_GreedyG.Find(key) : Context.pSearch->m_BestG.Find(key);
		if(pOldG && *pOldG <= newG)
			return false;
		if(Context.pSearch->m_Greedy)
			Context.pSearch->m_GreedyG.Set(key, newG);
		else
			Context.pSearch->m_BestG.Set(key, newG);
		AStarNode child;
		child.Core = endCore;
		child.FreezeTime = endFreezeTime;
		child.Grounded = endGrounded;
		child.G = newG;
		child.H = PfAStarContextHeuristic(Context, childPos);
		if(child.H < Context.pBestH->load(std::memory_order_relaxed))
			Context.pBestH->store(child.H, std::memory_order_relaxed);
		child.F = PfAStarContextPriority(Context, child, W);
		child.ParentIdx = curIdx;
		child.PrimIdx = primIdx;
		child.PrimTicks = ticks;
		child.TickOffset = cur.TickOffset + ticks;
		child.AimX = aimX;
		child.AimY = aimY;
		child.FreezeChainTicks = cur.FreezeChainTicks + chunkFreezeTicks;
		child.ForbiddenChainTicks = cur.ForbiddenChainTicks + chunkForbiddenTicks;
		child.Traj = traj;
		child.HookSegs = hookSegs;
		child.Inputs = inputs;
		vPending.push_back(std::move(child));
		return true;
	};
	// Context.pSearch->m_Nodes is appended by the worker and read by the renderer —
	// guard the mutation so a concurrent render snapshot never sees a
	// reallocation mid-read.
	auto fnFlushPending = [&]() {
		if(vPending.empty())
			return;
		std::lock_guard<std::mutex> lock((*Context.pDataMutex));
		for(AStarNode &pending : vPending)
		{
			const float PendingF = pending.F;
			const float PendingH = pending.H;
			const int PendingIdx = PfNodeAppend(*Context.pSearch, std::move(pending));
			// Greedy walk pushes F = H: the heap then pops pure best-first by
			// distance to the finish — the walk follows its best branch and
			// never rolls back to an older one.
			PfAStarHeapPush(Context.pSearch->m_Open, {PendingIdx, Context.pSearch->m_Greedy ? PendingH : PendingF, PendingH});
		}
		vPending.clear();
	};

	// Spawn (or re-spawn after a death) the sim bot at the given state.
	auto fnSpawnBot = [&](const PfAState &core, const vec2 &pos, int freezeTime, int tickOffset) -> CCharacter *
	{
		if(!PfSimWorldBot(pSimWorld, Context.pBaseWorld, LocalID))
			return nullptr;
		pSimWorld->m_GameTick = RootStartTick + tickOffset;
		CCharacter *pBot = PfSpawnSimBot(pSimWorld, LocalID, pos, core.Vel,
			core.HookState, core.HookPos, core.HookDir, core.HookTick,
			freezeTime, core.Jumped);
		if(pBot)
		{
			CCharacterCore c = pBot->GetCore();
			c.m_JumpedTotal = core.JumpedTotal;
			pBot->SetCore(c);
		}
		return pBot;
	};

	// ── Frozen node: fast-forward through all freeze ticks as one chunk ──
	if(cur.FreezeTime > 0)
	{
		CCharacter *pBot = fnSpawnBot(cur.Core, cur.Core.Pos, cur.FreezeTime, cur.TickOffset);
		if(!pBot)
			return 0;
		int ft = pBot->m_FreezeTime;
		if(ft <= 0)
			ft = 1;
		std::vector<CNetObj_PlayerInput> emptyInputs;
		emptyInputs.resize(ft);
		for(int t = 0; t < ft; t++)
		{
			mem_zero(&emptyInputs[t], sizeof(CNetObj_PlayerInput));
			emptyInputs[t].m_TargetY = -1; // aim up, avoid (0,0) target
		}
		PfChunkResult res;
		PfSimulateChunk(pSimWorld, LocalID, pBot, emptyInputs, RootStartTick + cur.TickOffset, res,
			Context.pForbiddenGrid, Context.pCustomFinishGrid, false, Context.ExactGoal, Context.ExactGoalPos,
			Context.TargetValid, Context.TargetPoint, Context.GoalRadius, Context.WholeFinishTile);
		if(res.died && !res.reachedFinish)
			return 0;
		PfAState endCore = cur.Core;
		endCore.Pos = res.endPos;
		endCore.Vel = res.endVel;
		endCore.HookState = res.endHookState;
		endCore.HookPos = res.endHookPos;
		endCore.HookDir = res.endHookDir;
		endCore.HookTick = res.endHookTick;
		endCore.Jumped = res.endJumped;
		endCore.JumpedTotal = res.endJumpedTotal;
		const int Ticks = res.ticksSimulated;
		if(Ticks > 0)
			res.inputs.resize(Ticks);
		if(Ticks > 0)
			fnPushChild(endCore, res.endFreezeTime, res.inputs, res.traj, res.hookSegs, Ticks,
				ft, res.forbiddenTicks, 0, 0, 0);
		fnFlushPending();
		return 0;
	}

		float hookLength = 380.0f;
		if(CCharacter *pBaseChar = Context.pBaseWorld->GetCharacterById(LocalID))
		{
			float hl = pBaseChar->GetCore().m_Tuning.m_HookLength;
			if(hl > 1.0f && hl < 10000.0f)
				hookLength = hl;
		}

		// Dynamic hook targets for this node (36 segments over 360°, cached per
		// 64px cell and re-validated against the stored tile from this position).
		const PfHookTargets *pHookTargets = nullptr;
		if(cur.Core.HookState == HOOK_IDLE)
			pHookTargets = PfAStarHookTargetsFor(*Context.pSearch, cur.Core, pColl, hookLength);

		bool hookIdle = (cur.Core.HookState == HOOK_IDLE);
		bool hookActive = (cur.Core.HookState == HOOK_FLYING || cur.Core.HookState == HOOK_GRABBED);

		// Per-tick systematic expansion: build EVERY valid single-tick input for
		// this state, simulate each one tick and push each surviving end state.
		// No candidate scoring, no beam width — the A* open set + BestG dedup
		// decide which branches survive, so G stays pure time and the first
		// finish reached is the fastest path the search can express.
		static const int aDirs[] = {-1, 0, 1};
		CNetObj_PlayerInput aCands[128];
		int aCandCodes[128];
		int nCands = 0;
		auto fnAddCand = [&](int dirIdx, int jump, int mode, vec2 aim) {
			if(nCands >= 128)
				return;
			mem_zero(&aCands[nCands], sizeof(CNetObj_PlayerInput));
			aCands[nCands].m_Direction = aDirs[dirIdx];
			aCands[nCands].m_Jump = jump;
			aCands[nCands].m_Hook = (mode != 0) ? 1 : 0;
			aCands[nCands].m_TargetX = (int)aim.x;
			aCands[nCands].m_TargetY = (int)aim.y;
			aCandCodes[nCands] = (1 + dirIdx) | (jump << 2) | (mode << 3);
			nCands++;
		};
		for(int d = 0; d < 3; d++)
		{
			for(int j = 0; j < 2; j++)
				fnAddCand(d, j, 0, vec2((float)aDirs[d] * 256.0f, -256.0f));
		}
		if(hookActive)
		{
			vec2 aimRel = cur.Core.HookPos - cur.Core.Pos;
			for(int d = 0; d < 3; d++)
			{
				for(int j = 0; j < 2; j++)
					fnAddCand(d, j, 1, aimRel);
			}
		}
		if(hookIdle && pHookTargets)
		{
			for(int s = 0; s < 36; s++)
			{
				const PfHookTarget &t = pHookTargets->aSeg[s];
				if(!t.Valid)
					continue;
				vec2 aim = t.AimPos - cur.Core.Pos;
				float d2 = aim.x * aim.x + aim.y * aim.y;
				if(d2 < 24.0f * 24.0f || d2 > hookLength * hookLength)
					continue;
				for(int d = 0; d < 3; d++)
					fnAddCand(d, 0, 2, aim);
			}
		}

		// Fast Sim (v6.15): one shared chunk result + one reusable input buffer
		// across all candidates — no per-candidate heap traffic — and the light
		// simulation path skips recording the trajectory/inputs/hook segs the
		// expansion never reads. Event-chunked rollout: each candidate holds its
		// input up to Context.ChunkSize ticks but the chunk is cut short at every
		// decision point (PfSimulateHold), so coarse search keeps the per-tick
		// decision granularity. G stays pure simulated ticks.
		const bool FastSim = Context.FastSim != 0;
		const int Chunk = pf_max(1, Context.ChunkSize);
		PfChunkResult res;
		const std::vector<CNetObj_PlayerInput> emptyInputs;
		const std::vector<vec2> emptyTraj;
		const std::vector<PfHookSeg> emptySegs;
		for(int ci = 0; ci < nCands; ci++)
		{
			if(Context.pRebuildPending && (ci & 15) == 0 && Context.pRebuildPending->load(std::memory_order_relaxed))
				return 0;
			CCharacter *pBot = fnSpawnBot(cur.Core, cur.Core.Pos, cur.FreezeTime, cur.TickOffset);
			if(!pBot)
				continue;
			PfSimulateHold(pSimWorld, LocalID, pBot, aCands[ci],
				RootStartTick + cur.TickOffset, Chunk, res,
				Context.pForbiddenGrid, Context.pCustomFinishGrid, FastSim, Context.ExactGoal, Context.ExactGoalPos,
				Context.TargetValid, Context.TargetPoint, Context.GoalRadius, Context.WholeFinishTile);
			if(res.died && !res.reachedFinish)
				continue;
			const PfChunkResult &Result = res;
			PfAState endCore = cur.Core;
			PfSeqApplyEnd(endCore, Result);
			// Chunk edges (more than 1 tick) carry their per-tick trajectory +
			// hook segments so the renderer draws the real arc (old chunk
			// rendering scheme); 1-tick edges stay exact chords.
			const bool ChunkEdge = Result.ticksSimulated > 1;
			const std::vector<vec2> &TrajUse = ChunkEdge ? Result.traj : emptyTraj;
			const std::vector<PfHookSeg> &SegsUse = ChunkEdge ? Result.hookSegs : emptySegs;
			fnPushChild(endCore, Result.endFreezeTime, emptyInputs, TrajUse, SegsUse, Result.ticksSimulated, Result.freezeTicks, Result.forbiddenTicks, aCandCodes[ci],
				aCands[ci].m_TargetX, aCands[ci].m_TargetY);
		}
	if(Context.Algorithm == 1)
	{
		int beamK = PfAStarContextBeamWidth(Context);
		if((int)vPending.size() > beamK)
		{
			std::sort(vPending.begin(), vPending.end(), [](const AStarNode &a, const AStarNode &b) { return a.F < b.F; });
			std::lock_guard<std::mutex> lock((*Context.pDataMutex));
			for(int i = beamK; i < (int)vPending.size(); i++)
			{
				const float PendingF = vPending[i].F;
				const float PendingH = vPending[i].H;
				const int PendingIdx = PfNodeAppend(*Context.pSearch, std::move(vPending[i]));
				Context.pSearch->m_BeamReserve.push_back({PendingIdx, PendingF, PendingH});
			}
			vPending.resize(beamK);
		}
	}
	fnFlushPending();
	// v6.15: beam trim with slack. The open set sits at the cap for most of a
	// Beam run, and the old full std::sort of all cap entries ran on EVERY
	// expansion (open pinned at beamWidth*4 = ~230k comparisons per expansion
	// — that alone collapsed the expansion rate near the finish). nth_element
	// partitions in O(n), the kept prefix is re-heapified (reversed comparator
	// — the manual heap functions keep a min-heap), the reserve order is
	// irrelevant (it is sorted on re-seed). The trim now fires once per cap
	// new entries instead of once per expansion.
	if(Context.Algorithm == 1 && (int)Context.pSearch->m_Open.size() > PfAStarContextBeamWidth(Context) * 8)
	{
		const int cap = PfAStarContextBeamWidth(Context) * 4;
		std::lock_guard<std::mutex> lock((*Context.pDataMutex));
		std::nth_element(Context.pSearch->m_Open.begin(), Context.pSearch->m_Open.begin() + cap, Context.pSearch->m_Open.end(), PfAOpenLess);
		Context.pSearch->m_BeamReserve.insert(Context.pSearch->m_BeamReserve.end(), Context.pSearch->m_Open.begin() + cap, Context.pSearch->m_Open.end());
		Context.pSearch->m_Open.resize(cap);
		auto HeapGreater = [](const CBotNet::KxPfOpenEnt &a, const CBotNet::KxPfOpenEnt &b) { return PfAOpenLess(b, a); };
		std::make_heap(Context.pSearch->m_Open.begin(), Context.pSearch->m_Open.end(), HeapGreater);
	}

	return 0;
}


int CBotNet::PfAStarStep()
{
	PfAStarRunContext Context = PfMakeAStarRunContext();
	Context.GoalIdx = m_PfAGoalIdx;
	const int Result = PfAStarStep(Context);
	m_PfAGoalIdx = Context.GoalIdx;
	return Result;
}

const PfHookTargets *CBotNet::PfAStarHookTargetsFor(const PfAState &core, CCollision *pColl, float hookLength)
{
	return PfAStarHookTargetsFor(m_PfSearch, core, pColl, hookLength);
}

// Build the visual path + hook segments along the parent chain (no
// re-simulation): frozen nodes replay their cached per-tick trajectory,
// single-tick nodes derive the parent.Pos → Pos segment and the grab seg.
void CBotNet::PfBuildNodePath(PfAStarSearchState &Search, int targetIdx, std::vector<vec2> &newPath, std::vector<PfHookSeg> &newHookSegs)
{
	newPath.clear();
	newHookSegs.clear();
	if(targetIdx < 0 || targetIdx >= PfNodeTotal(Search))
		return;

	std::vector<int> vPathIdx;
	for(int idx = targetIdx; idx >= 0;)
	{
		AStarNode Node = PfNodeGet(Search, idx);
		vPathIdx.push_back(idx);
		idx = Node.ParentIdx;
	}
	std::reverse(vPathIdx.begin(), vPathIdx.end());

	// Chunk edges carry their stored per-tick trajectory (v6.15, same scheme
	// as the old chunk pathfinder): the renderer replays node.Traj so the
	// drawn path follows the real arc instead of a straight parent→child
	// chord that looked like a gap. 1-tick edges stay exact chords.
	newPath.push_back(PfNodeGet(Search, vPathIdx[0]).Core.Pos);
	for(size_t i = 1; i < vPathIdx.size(); i++)
	{
		const AStarNode node = PfNodeGet(Search, vPathIdx[i]);
		if(!node.Traj.empty())
		{
			for(size_t k = 1; k < node.Traj.size(); k++)
				newPath.push_back(node.Traj[k]);
			for(const auto &seg : node.HookSegs)
				newHookSegs.push_back(seg);
			continue;
		}
		newPath.push_back(node.Core.Pos);
		const AStarNode parent = PfNodeGet(Search, vPathIdx[i - 1]);
		if(node.Core.HookState == HOOK_GRABBED && parent.Core.HookState != HOOK_GRABBED)
			newHookSegs.push_back({node.Core.Pos, node.Core.HookPos});
	}
}

void CBotNet::PfAStarResimulatePath(int targetIdx)
{
	if(targetIdx < 0 || targetIdx >= PfNodeTotal())
		return;
	std::vector<vec2> newPath;
	std::vector<PfHookSeg> newHookSegs;
	PfBuildNodePath(m_PfSearch, targetIdx, newPath, newHookSegs);
	std::lock_guard<std::mutex> lock(m_PfDataMutex);
	m_PfVPath = std::move(newPath);
	m_PfVHookSegs = std::move(newHookSegs);
}

// Live preview while searching: show the path to the open node closest
// to a finish (lowest H). Throttled by the caller.
void CBotNet::PfAStarUpdatePreview()
{
	if(PfNodeTotal() == 0 || m_PfSearch.m_Open.empty())
		return;

	// The open heap stores (idx, F, H) — the scan needs no node reads.
	int bestIdx = -1;
	float bestH = 1e18f;
	for(const KxPfOpenEnt &ent : m_PfSearch.m_Open)
	{
		if(ent.Idx < 0 || ent.Idx >= PfNodeTotal())
			continue;
		if(ent.H < bestH)
		{
			bestH = ent.H;
			bestIdx = ent.Idx;
		}
	}
	if(bestIdx < 0)
		return;

	PfAStarResimulatePath(bestIdx);
}

// Same preview for a caller-supplied search (the RT worker): pick the open
// node closest to a finish and write its parent-chain path into the caller's
// buffer under the caller's mutex. No re-simulation — the node chain already
// carries the per-tick trajectory, exactly like the final reconstruction.
void CBotNet::PfAStarUpdatePreviewFor(PfAStarRunContext &Context)
{
	if(!Context.pSearch || !Context.pPreviewPath)
		return;
	PfAStarSearchState &Search = *Context.pSearch;
	if(PfNodeTotal(Search) == 0 || Search.m_Open.empty())
		return;

	int bestIdx = -1;
	float bestH = 1e18f;
	for(const KxPfOpenEnt &ent : Search.m_Open)
	{
		if(ent.Idx < 0 || ent.Idx >= PfNodeTotal(Search))
			continue;
		if(ent.H < bestH)
		{
			bestH = ent.H;
			bestIdx = ent.Idx;
		}
	}
	if(bestIdx < 0)
		return;

	std::vector<vec2> vPath;
	std::vector<PfHookSeg> vSegs;
	PfBuildNodePath(Search, bestIdx, vPath, vSegs);
	if(vPath.empty())
		return;
	if(Context.LivePrefix && Context.pOwner)
	{
		std::vector<CNetObj_PlayerInput> vInputs;
		PfBuildNodeInputs(Search, bestIdx, vInputs);
		Context.pOwner->RtPfPublishLivePrefix(Context, std::move(vInputs));
	}
	if(Context.pPreviewMutex)
	{
		std::lock_guard<std::mutex> Lock(*Context.pPreviewMutex);
		*Context.pPreviewPath = std::move(vPath);
	}
	else
		*Context.pPreviewPath = std::move(vPath);
}

bool CBotNet::RtPfReplayInputs(PfAStarRunContext &Context, const std::vector<CNetObj_PlayerInput> &vInputs, PfChunkResult &Result)
{
	if(vInputs.empty() || PfSearchCancelled(Context))
		return false;
	// Search edges restore only the lattice state and are simulated in a
	// reused world. Playback positions must come from one continuous run
	// with the entire character and world state of this anchor.
	CGameWorld World;
	World.CopyWorldIsolated(Context.pBaseWorld);
	CCharacter *pChar = World.GetCharacterById(Context.LocalID);
	if(!pChar)
		return false;
	const CNetObj_PlayerInput Previous = pChar->GetLatestInput();
	std::vector<CNetObj_PlayerInput> vReplay = vInputs;
	for(auto &Input : vReplay)
	{
		Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
		Input.m_Fire = (Previous.m_Fire + (Previous.m_Fire & 1)) & 0x3f;
		Input.m_NextWeapon = Previous.m_NextWeapon;
		Input.m_PrevWeapon = Previous.m_PrevWeapon;
		Input.m_WantedWeapon = 0;
	}
	PfSimulateChunk(&World, Context.LocalID, pChar, vReplay, Context.SimStartTick, Result,
		Context.pForbiddenGrid, Context.pCustomFinishGrid, false, Context.ExactGoal, Context.ExactGoalPos,
		Context.TargetValid, Context.TargetPoint, Context.GoalRadius, Context.WholeFinishTile);
	if(PfSearchCancelled(Context) || Result.died || Result.forbiddenTicks > 0 ||
		(!Context.FreezeSupport && Result.freezeTicks > 0 && Context.RootFreeze == 0) || Result.traj.size() < 2)
		return false;
	Result.inputs.resize(Result.traj.size() - 1);
	return true;
}

// Replace only the future tail, and only with a replay-checked extension
// of the inputs we already sent.
void CBotNet::RtPfPublishLivePrefix(PfAStarRunContext &Context, std::vector<CNetObj_PlayerInput> vInputs)
{
	if(vInputs.empty())
		return;
	{
		std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
		const int Played = m_RtPfPlayIdx;
		const int End = Context.LiveBufferLimit > 0 ?
			std::min((int)vInputs.size(), Played + Context.LiveBufferLimit) : (int)vInputs.size();
		const int BufferedEnd = m_RtPfOutValid && m_RtPfOutTruncateTo >= 0 ?
			m_RtPfOutTruncateTo + (int)m_RtPfOutInputs.size() : (int)m_RtPfInputs.size();
		if(End <= std::max(Played, BufferedEnd))
			return;
		vInputs.resize(End);
	}
	PfChunkResult Replay;
	if(!RtPfReplayInputs(Context, vInputs, Replay))
		return;
	std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
	if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
		return;
	const int Played = pf_clamp(m_RtPfPlayIdx, 0, (int)m_RtPfInputs.size());
	const int End = (int)Replay.inputs.size();
	if(End <= Played || End <= (int)m_RtPfInputs.size())
		return;
	for(int I = 0; I < Played; ++I)
	{
		const auto &A = m_RtPfInputs[I];
		const auto &B = Replay.inputs[I];
		if(A.m_Direction != B.m_Direction || A.m_Jump != B.m_Jump || A.m_Hook != B.m_Hook ||
			A.m_TargetX != B.m_TargetX || A.m_TargetY != B.m_TargetY)
			return;
	}
	m_RtPfOutInputs.assign(Replay.inputs.begin() + Played, Replay.inputs.end());
	m_RtPfOutPath.assign(Replay.traj.begin() + Played + 1, Replay.traj.end());
	m_RtPfOutSegs.clear();
	for(const PfHookSeg &Seg : Replay.hookSegs)
	{
		for(int I = Played; I < End; ++I)
			if(Replay.traj[I + 1] == Seg.teePos)
			{
				m_RtPfOutSegs.push_back({Seg.teePos, Seg.hookPos, I - Played});
				break;
			}
	}
	m_RtPfOutTruncateTo = Played;
	m_RtPfOutValid = true;
}

// The native kernel has already replayed this package from its immutable root.
// Publish only an extension of the exact inputs consumed by the main thread.
static bool PfNativeSameInput(const CNetObj_PlayerInput &A, const CNetObj_PlayerInput &B)
{
	return A.m_Direction == B.m_Direction && A.m_TargetX == B.m_TargetX && A.m_TargetY == B.m_TargetY &&
	       A.m_Jump == B.m_Jump && A.m_Fire == B.m_Fire && A.m_Hook == B.m_Hook &&
	       A.m_PlayerFlags == B.m_PlayerFlags && A.m_WantedWeapon == B.m_WantedWeapon &&
	       A.m_NextWeapon == B.m_NextWeapon && A.m_PrevWeapon == B.m_PrevWeapon;
}

void CBotNet::RtPfPublishVerifiedPrefix(PfAStarRunContext &Context, const PfChunkResult &Replay)
{
	if(!Context.LivePrefix || PfSearchCancelled(Context) || Replay.inputs.empty() || Replay.died ||
		Replay.freezeTicks != 0 || Replay.forbiddenTicks != 0 || Replay.endFreezeTime != 0 ||
		Replay.inputs.size() > (size_t)std::numeric_limits<int>::max() ||
		Replay.traj.size() != Replay.inputs.size() + 1 || Replay.ticksSimulated != (int)Replay.inputs.size() ||
		Replay.states.size() != Replay.inputs.size() || Replay.freezes.size() != Replay.inputs.size() ||
		Replay.hookTicks.size() != Replay.hookSegs.size() || Replay.traj.front() != Context.RootCore.Pos)
		return;
	std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
	if(PfSearchCancelled(Context) || m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
		m_RtPfRebuildPending.load(std::memory_order_relaxed) ||
		m_RtPfFreshRootRequested.load(std::memory_order_relaxed) || Context.SimStartTick != m_RtPfAnchorTick ||
		m_RtPfInputs.size() > (size_t)std::numeric_limits<int>::max())
		return;
	const int Played = m_RtPfPlayIdx;
	if(Played < 0 || (size_t)Played > m_RtPfInputs.size())
		return;
	const int Keep = m_RtPfReady ?
				 (int)std::min<int64_t>((int64_t)m_RtPfInputs.size(), (int64_t)Played + std::max(0, Context.RtCommitTicks)) :
				 Played;
	if((size_t)Keep > Replay.inputs.size() || (int64_t)Context.SimStartTick + Keep > std::numeric_limits<int>::max() ||
		(!m_RtPfReady && (!m_RtPfAnchorPosted || m_RtPfStartupInputs.size() != (size_t)Played)))
		return;
	const int End = Context.LiveBufferLimit > 0 ?
				(int)std::min<int64_t>((int64_t)Replay.inputs.size(), (int64_t)Played + Context.LiveBufferLimit) :
				(int)Replay.inputs.size();
	int64_t BufferedEnd = (int64_t)m_RtPfInputs.size();
	if(m_RtPfOutValid)
	{
		if(m_RtPfOutTruncateTo < 0 || (size_t)m_RtPfOutTruncateTo > m_RtPfInputs.size() ||
			m_RtPfOutInputs.size() > (size_t)std::numeric_limits<int>::max())
			return;
		BufferedEnd = std::max(BufferedEnd, (int64_t)m_RtPfOutTruncateTo + (int64_t)m_RtPfOutInputs.size());
	}
	if(End <= Keep || End <= BufferedEnd)
		return;
	for(int I = 0; I < Keep; ++I)
		if(!PfNativeSameInput(m_RtPfInputs[I], Replay.inputs[I]) ||
			Replay.states[I].Pos != Replay.traj[(size_t)I + 1] || Replay.freezes[I] != 0)
			return;
	for(int I = Keep; I < End; ++I)
		if(Replay.states[I].Pos != Replay.traj[(size_t)I + 1] || Replay.freezes[I] != 0)
			return;
	std::vector<RtPfHookSeg> Segments;
	int PreviousHookTick = -1;
	for(size_t I = 0; I < Replay.hookSegs.size(); ++I)
	{
		const int Tick = Replay.hookTicks[I];
		const PfHookSeg &Seg = Replay.hookSegs[I];
		if(Tick <= PreviousHookTick || Tick < 0 || (size_t)Tick >= Replay.inputs.size() ||
			Seg.teePos != Replay.states[Tick].Pos || Seg.hookPos != Replay.states[Tick].HookPos ||
			Replay.states[Tick].HookState != HOOK_GRABBED ||
			(Tick > 0 ? Replay.states[Tick - 1].HookState : Context.RootCore.HookState) == HOOK_GRABBED)
			return;
		PreviousHookTick = Tick;
		if(Tick >= Keep && Tick < End)
			Segments.push_back({Seg.teePos, Seg.hookPos, Tick - Keep});
	}
	if(PfSearchCancelled(Context) || m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
		m_RtPfRebuildPending.load(std::memory_order_relaxed) ||
		m_RtPfFreshRootRequested.load(std::memory_order_relaxed))
		return;
	m_RtPfOutInputs.assign(Replay.inputs.begin() + Keep, Replay.inputs.begin() + End);
	m_RtPfOutPath.assign(Replay.traj.begin() + (size_t)Keep + 1, Replay.traj.begin() + (size_t)End + 1);
	m_RtPfOutStates.assign(Replay.states.begin() + Keep, Replay.states.begin() + End);
	m_RtPfOutFreeze.assign(Replay.freezes.begin() + Keep, Replay.freezes.begin() + End);
	m_RtPfOutSegs = std::move(Segments);
	m_RtPfOutTruncateTo = Keep;
	m_RtPfOutRoot = {m_RtPfEpoch, Context.SimStartTick + Keep, Keep,
		Keep > 0 ? Replay.states[Keep - 1] : Context.RootCore,
		Keep > 0 ? Replay.freezes[Keep - 1] : Context.RootFreeze};
	m_RtPfOutValid = true;
}

// Final reconstruction: full input package + trajectory from the root to
// the goal node. Stops the worker first — it is called from the main
// thread after the search result arrives (or from the Stop button).
void CBotNet::PfAStarReconstruct()
{
	PfThreadStop();
	// v6.15: the replay-verified refined package replaces the chunked node chain.
	if(m_PfARefined)
	{
		std::lock_guard<std::mutex> lock(m_PfDataMutex);
		m_PfVPath = m_PfARefinedPath;
		m_PfVHookSegs = m_PfARefinedSegs;
		m_PfFullInputs = m_PfARefinedInputs;
		m_PfFullInputsIdx = 0;
		m_PfCurPos = m_PfARefinedEnd.Pos;
		m_PfCurVel = m_PfARefinedEnd.Vel;
		m_PfCurHookState = m_PfARefinedEnd.HookState;
		m_PfCurHookPos = m_PfARefinedEnd.HookPos;
		m_PfCurHookDir = m_PfARefinedEnd.HookDir;
		m_PfCurHookTick = m_PfARefinedEnd.HookTick;
		m_PfCurJumped = m_PfARefinedEnd.Jumped;
		m_PfCurFreezeTime = m_PfARefinedEndFreeze;
		return;
	}
	// Ordinary routes come only from the new kernel's native-verified package.
	// An incomplete or rejected package must never fall back to the legacy tree.
	if(!m_PfUseExactGoal)
	{
		m_PfAGoalIdx = -1;
		m_PfAPathReady = false;
		m_PfFullInputs.clear();
		std::lock_guard<std::mutex> Lock(m_PfDataMutex);
		m_PfVPath.clear();
		m_PfVHookSegs.clear();
		return;
	}
	if(m_PfAGoalIdx < 0 || m_PfAGoalIdx >= PfNodeTotal())
		return;
	const AStarNode GoalNode = PfNodeGet(m_PfAGoalIdx);
	const bool FreezeSupport = PfEffortFreezeSupport();
	if(!FreezeSupport && GoalNode.FreezeChainTicks > 0)
	{
		dbg_msg("pathfinder", "reconstruction rejected: goal node carries %d freeze ticks", GoalNode.FreezeChainTicks);
		m_PfAGoalIdx = -1;
		return;
	}
	if(GoalNode.ForbiddenChainTicks > 0)
	{
		dbg_msg("pathfinder", "reconstruction rejected: goal node carries %d forbidden ticks", GoalNode.ForbiddenChainTicks);
		m_PfAGoalIdx = -1;
		return;
	}

	PfBuildNodeInputs(m_PfSearch, m_PfAGoalIdx, m_PfFullInputs);
	PfAStarResimulatePath(m_PfAGoalIdx);
	m_PfFullInputsIdx = 0;
	m_PfCurPos = GoalNode.Core.Pos;
	m_PfCurVel = GoalNode.Core.Vel;
	m_PfCurHookState = GoalNode.Core.HookState;
	m_PfCurHookPos = GoalNode.Core.HookPos;
	m_PfCurHookDir = GoalNode.Core.HookDir;
	m_PfCurHookTick = GoalNode.Core.HookTick;
	m_PfCurJumped = GoalNode.Core.Jumped;
	m_PfCurFreezeTime = GoalNode.FreezeTime;
}

void CBotNet::PfBuildNodeInputs(PfAStarSearchState &Search, int GoalIdx, std::vector<CNetObj_PlayerInput> &vInputs)
{
	vInputs.clear();
	if(GoalIdx < 0 || GoalIdx >= PfNodeTotal(Search))
		return;
	std::vector<int> vPathIdx;
	for(int idx = GoalIdx; idx >= 0;)
	{
		AStarNode Node = PfNodeGet(Search, idx);
		vPathIdx.push_back(idx);
		idx = Node.ParentIdx;
	}
	std::reverse(vPathIdx.begin(), vPathIdx.end());

	for(size_t i = 1; i < vPathIdx.size(); i++)
	{
		const AStarNode node = PfNodeGet(Search, vPathIdx[i]);
		if(node.PrimIdx == 0)
		{
			for(size_t k = 0; k < node.Inputs.size(); k++)
				vInputs.push_back(node.Inputs[k]);
			continue;
		}
		const int bits = node.PrimIdx - 1;
		const int dirIdx = bits & 3;
		const int jump = (bits >> 2) & 1;
		const int mode = (bits >> 3) & 3;
		CNetObj_PlayerInput in;
		mem_zero(&in, sizeof(in));
		in.m_Direction = dirIdx - 1;
		in.m_Jump = jump;
		in.m_Hook = (mode != 0) ? 1 : 0;
		if(mode == 0)
		{
			in.m_TargetX = (dirIdx - 1) * 256;
			in.m_TargetY = -256;
		}
		else if(mode == 1)
		{
			const AStarNode parent = PfNodeGet(Search, vPathIdx[i - 1]);
			in.m_TargetX = (int)(parent.Core.HookPos.x - parent.Core.Pos.x);
			in.m_TargetY = (int)(parent.Core.HookPos.y - parent.Core.Pos.y);
		}
		else
		{
			// Hook fire: aim at the exact coordinates the search validated
			// (dynamic hook target hit point), stored on the node itself.
			in.m_TargetX = node.AimX;
			in.m_TargetY = node.AimY;
		}
		// v6.15: chunked rollout — the held input was validated for PrimTicks
		// ticks (1 for per-tick nodes / refined edges).
		const int Repeat = pf_max(1, node.PrimTicks);
		for(int t = 0; t < Repeat; t++)
			vInputs.push_back(in);
	}
}

// =========================================================
// v6.15 windowed per-tick refinement ("polish"). The chunked search finds a
// path fast, then every window (adjacent chunk-edge pair) is re-searched with
// an exact per-tick W=1 A* to the SAME bit-exact end state — a replacement is
// accepted only when strictly fewer ticks are found, and the assembled input
// package is replay-verified from the root before it replaces the chunk
// result (verify failure → the chunk path is kept, refinement discarded).
// =========================================================
bool CBotNet::PfRefStateEq(const PfAState &a, const PfAState &b)
{
	return a.Pos.x == b.Pos.x && a.Pos.y == b.Pos.y &&
		a.Vel.x == b.Vel.x && a.Vel.y == b.Vel.y &&
		a.HookState == b.HookState &&
		a.HookPos.x == b.HookPos.x && a.HookPos.y == b.HookPos.y &&
		a.HookDir.x == b.HookDir.x && a.HookDir.y == b.HookDir.y &&
		a.HookTick == b.HookTick &&
		a.Jumped == b.Jumped && a.JumpedTotal == b.JumpedTotal;
}

int CBotNet::PfRefineWindowSearch(PfAStarRunContext &Context, const PfAState &Start, int StartFreeze, bool StartGrounded, int StartTickOffset,
	const PfAState &Target, int TargetFreeze, bool TargetGrounded, bool ToFinish, int NodeBudget, int64_t &TickBudget,
	std::vector<CNetObj_PlayerInput> &OutInputs, std::vector<PfAState> &OutStates)
{
	OutInputs.clear();
	OutStates.clear();
	CGameWorld *pSimWorld = Context.pSimWorld;
	if(TickBudget <= 0 || NodeBudget <= 0 || !pSimWorld)
		return -1;
	if(Context.pGoalTiles->empty() && !Context.TargetValid && !Context.ExactGoal)
		return -1;
	const int LocalID = Context.LocalID;
	CCollision *pColl = pSimWorld->Collision();
	if(!pColl || !Context.pBaseWorld->GetCharacterById(LocalID))
		return -1;
	float hookLength = 380.0f;
	if(CCharacter *pBaseChar = Context.pBaseWorld->GetCharacterById(LocalID))
	{
		float hl = pBaseChar->GetCore().m_Tuning.m_HookLength;
		if(hl > 1.0f && hl < 10000.0f)
			hookLength = hl;
	}
	const bool freezeSupport = Context.FreezeSupport != 0;
	const bool FastSim = Context.FastSim != 0;

	std::vector<AStarNode> vNodes;
	std::vector<KxPfOpenEnt> vOpen;
	KxPfGMap BestG;
	vNodes.reserve(1024);
	vOpen.reserve(1024);

	AStarNode root;
	root.Core = Start;
	root.FreezeTime = StartFreeze;
	root.Grounded = StartGrounded;
	root.G = 0.0f;
	root.H = PfAStarContextHeuristic(Context, Start.Pos);
	root.F = root.G + root.H; // W = 1: the window replacement is locally optimal
	root.ParentIdx = -1;
	root.PrimIdx = -1;
	root.PrimTicks = 0;
	root.TickOffset = 0;
	root.AimX = 0;
	root.AimY = 0;
	root.FreezeChainTicks = 0;
	root.ForbiddenChainTicks = 0;
	vNodes.push_back(std::move(root));
	BestG.Set(PfAStarKey(Start, StartFreeze, StartGrounded), 0.0f);
	PfAStarHeapPush(vOpen, {0, vNodes[0].F, vNodes[0].H});

	const uint64_t TargetKey = PfAStarKey(Target, TargetFreeze, TargetGrounded);
	int GoalIdx = -1;

	auto fnSpawn = [&](const PfAState &st, int freezeTime) -> CCharacter * {
		CCharacter *pBot = PfSimWorldBot(pSimWorld, Context.pBaseWorld, LocalID);
		if(!pBot)
			return nullptr;
		pBot = PfSpawnSimBot(pSimWorld, LocalID, st.Pos, st.Vel,
			st.HookState, st.HookPos, st.HookDir, st.HookTick, freezeTime, st.Jumped);
		if(!pBot)
			return nullptr;
		CCharacterCore c = pBot->GetCore();
		c.m_JumpedTotal = st.JumpedTotal;
		pBot->SetCore(c);
		return pBot;
	};

	PfChunkResult res;
	std::vector<CNetObj_PlayerInput> oneInput(1);

	while(!vOpen.empty() && !PfSearchCancelled(Context) &&
		(int)vNodes.size() < NodeBudget && TickBudget > 0)
	{
		const KxPfOpenEnt ent = PfAStarHeapPop(vOpen);
		const int curIdx = ent.Idx;
		AStarNode cur = vNodes[curIdx];
		{
			const float *pG = BestG.Find(PfAStarKey(cur.Core, cur.FreezeTime, cur.Grounded));
			if(!pG || *pG < cur.G - 0.001f)
				continue; // stale
		}

		if(ToFinish)
		{
			if(PfAStarContextAtGoal(Context, cur.Core.Pos) && (freezeSupport || cur.FreezeChainTicks == 0) && cur.ForbiddenChainTicks == 0)
			{
				GoalIdx = curIdx;
				break;
			}
		}
		else if(cur.FreezeTime == TargetFreeze && PfRefStateEq(cur.Core, Target))
		{
			GoalIdx = curIdx;
			break;
		}

		pSimWorld->m_Teams = Context.pBaseWorld->m_Teams;
		pSimWorld->m_Core.m_vSwitchers = Context.pBaseWorld->m_Core.m_vSwitchers;
		pSimWorld->m_PredictedEvents.clear();

		static const int aDirs[] = {-1, 0, 1};
		CNetObj_PlayerInput aCands[128];
		int aCandCodes[128];
		int nCands = 0;
		auto fnAddCand = [&](int dirIdx, int jump, int mode, vec2 aim) {
			if(nCands >= 128)
				return;
			mem_zero(&aCands[nCands], sizeof(CNetObj_PlayerInput));
			aCands[nCands].m_Direction = aDirs[dirIdx];
			aCands[nCands].m_Jump = jump;
			aCands[nCands].m_Hook = (mode != 0) ? 1 : 0;
			aCands[nCands].m_TargetX = (int)aim.x;
			aCands[nCands].m_TargetY = (int)aim.y;
			aCandCodes[nCands] = (1 + dirIdx) | (jump << 2) | (mode << 3);
			nCands++;
		};
		for(int d = 0; d < 3; d++)
		{
			for(int j = 0; j < 2; j++)
				fnAddCand(d, j, 0, vec2((float)aDirs[d] * 256.0f, -256.0f));
		}
		const bool hookIdle = (cur.Core.HookState == HOOK_IDLE);
		const bool hookActive = (cur.Core.HookState == HOOK_FLYING || cur.Core.HookState == HOOK_GRABBED);
		if(hookActive)
		{
			vec2 aimRel = cur.Core.HookPos - cur.Core.Pos;
			for(int d = 0; d < 3; d++)
			{
				for(int j = 0; j < 2; j++)
					fnAddCand(d, j, 1, aimRel);
			}
		}
		if(hookIdle)
		{
			const PfHookTargets *pHookTargets = PfAStarHookTargetsFor(*Context.pSearch, cur.Core, pColl, hookLength);
			if(pHookTargets)
			{
				for(int s = 0; s < 36; s++)
				{
					const PfHookTarget &t = pHookTargets->aSeg[s];
					if(!t.Valid)
						continue;
					vec2 aim = t.AimPos - cur.Core.Pos;
					float d2 = aim.x * aim.x + aim.y * aim.y;
					if(d2 < 24.0f * 24.0f || d2 > hookLength * hookLength)
						continue;
					for(int d = 0; d < 3; d++)
						fnAddCand(d, 0, 2, aim);
				}
			}
		}

		for(int ci = 0; ci < nCands; ci++)
		{
			CCharacter *pBot = fnSpawn(cur.Core, cur.FreezeTime);
			if(!pBot)
				continue;
			oneInput[0] = aCands[ci];
			PfSimulateChunk(pSimWorld, LocalID, pBot, oneInput,
				Context.SimStartTick + StartTickOffset + cur.TickOffset, res,
				Context.pForbiddenGrid, Context.pCustomFinishGrid, FastSim, Context.ExactGoal, Context.ExactGoalPos,
				Context.TargetValid, Context.TargetPoint, Context.GoalRadius, Context.WholeFinishTile);
			TickBudget -= pf_max(1, res.ticksSimulated);
			if(res.died && !res.reachedFinish)
				continue;
			if(res.forbiddenTicks > 0)
				continue;
			if(res.freezeTicks > 0)
				continue; // conservative: windows never pass through freeze
			PfAState endCore = cur.Core;
			endCore.Pos = res.endPos;
			endCore.Vel = res.endVel;
			endCore.HookState = res.endHookState;
			endCore.HookPos = res.endHookPos;
			endCore.HookDir = res.endHookDir;
			endCore.HookTick = res.endHookTick;
			endCore.Jumped = res.endJumped;
			endCore.JumpedTotal = res.endJumpedTotal;
			const bool endGrounded = pColl->IsOnGround(endCore.Pos, CCharacterCore::PhysicalSize());
			const float newG = cur.G + (float)pf_max(1, res.ticksSimulated);
			const uint64_t key = PfAStarKey(endCore, res.endFreezeTime, endGrounded);
			const float *pOldG = BestG.Find(key);
			if(pOldG && *pOldG <= newG)
				continue;
			BestG.Set(key, newG);
			AStarNode child;
			child.Core = endCore;
			child.FreezeTime = res.endFreezeTime;
			child.Grounded = endGrounded;
			child.G = newG;
			child.H = PfAStarContextHeuristic(Context, endCore.Pos);
			child.F = child.G + child.H;
			child.ParentIdx = curIdx;
			child.PrimIdx = aCandCodes[ci];
			child.PrimTicks = pf_max(1, res.ticksSimulated);
			child.TickOffset = cur.TickOffset + child.PrimTicks;
			child.AimX = aCands[ci].m_TargetX;
			child.AimY = aCands[ci].m_TargetY;
			child.FreezeChainTicks = cur.FreezeChainTicks;
			child.ForbiddenChainTicks = cur.ForbiddenChainTicks;
			child.Traj.clear();
			child.Inputs.clear();
			child.HookSegs.clear();
			vNodes.push_back(std::move(child));
			PfAStarHeapPush(vOpen, {(int)vNodes.size() - 1, vNodes.back().F, vNodes.back().H});
		}
	}

	if(GoalIdx < 0)
		return -1;
	// Reconstruct the window inputs + per-tick states (root → goal).
	std::vector<int> vPath;
	for(int idx = GoalIdx; idx >= 0; idx = vNodes[idx].ParentIdx)
		vPath.push_back(idx);
	std::reverse(vPath.begin(), vPath.end());
	for(size_t k = 1; k < vPath.size(); k++)
	{
		const AStarNode &node = vNodes[vPath[k]];
		const int bits = node.PrimIdx - 1;
		const int dirIdx = bits & 3;
		const int jump = (bits >> 2) & 1;
		const int mode = (bits >> 3) & 3;
		CNetObj_PlayerInput in;
		mem_zero(&in, sizeof(in));
		in.m_Direction = dirIdx - 1;
		in.m_Jump = jump;
		in.m_Hook = (mode != 0) ? 1 : 0;
		in.m_TargetX = node.AimX;
		in.m_TargetY = node.AimY;
		const int Repeat = pf_max(1, node.PrimTicks);
		for(int t = 0; t < Repeat; t++)
		{
			OutInputs.push_back(in);
			OutStates.push_back(node.Core);
		}
	}
	return (int)vNodes[GoalIdx].G;
}

bool CBotNet::PfRefineFoundPath(PfAStarRunContext &Context, PfChunkResult &Result)
{
	if(Context.GoalIdx < 0 || Context.GoalIdx >= PfNodeTotal(*Context.pSearch))
		return false;
	struct RefEnt
	{
		PfAState Core;
		int FreezeTime;
		bool Grounded;
		int Ticks;   // edge ticks from the previous entry
		int PrimIdx; // packed input (+1), 0 = frozen fast-forward, -1 = root
		int AimX, AimY;
		int TickOffset;
	};
	std::vector<RefEnt> vChain;
	{
		for(int idx = Context.GoalIdx; idx >= 0;)
		{
			const AStarNode Node = PfNodeGet(*Context.pSearch, idx);
			RefEnt e;
			e.Core = Node.Core;
			e.FreezeTime = Node.FreezeTime;
			e.Grounded = Node.Grounded;
			e.Ticks = Node.PrimTicks;
			e.PrimIdx = Node.PrimIdx;
			e.AimX = Node.AimX;
			e.AimY = Node.AimY;
			e.TickOffset = 0;
			vChain.push_back(e);
			idx = Node.ParentIdx;
		}
		std::reverse(vChain.begin(), vChain.end());
	}
	if(vChain.empty() || vChain[0].PrimIdx != -1)
		return false;
	for(const RefEnt &e : vChain)
	{
		if(e.PrimIdx == 0)
		{
			// frozen fast-forward edges carry per-tick zero inputs stored on the
			// node — refinement does not touch freeze routes (conservative).
			dbg_msg("pathfinder", "refinement skipped: path passes through freeze");
			return false;
		}
	}

	int64_t TickBudget = 1500000;
	const int Passes = pf_clamp(Context.PolishPasses, 0, 8);
	int SavedTicks = 0;
	for(int pass = 0; pass < Passes && TickBudget > 0; pass++)
	{
		bool Improved = false;
		size_t i = 0;
		while(i + 1 < vChain.size() && TickBudget > 0 && !PfSearchCancelled(Context))
		{
			const size_t j = (i + 2 < vChain.size()) ? i + 2 : vChain.size() - 1;
			if(j <= i + 1)
			{
				i++;
				continue;
			}
			int windowTicks = 0;
			for(size_t k = i + 1; k <= j; k++)
				windowTicks += vChain[k].Ticks;
			if(windowTicks <= 1)
			{
				i++;
				continue;
			}
			std::vector<CNetObj_PlayerInput> vWinInputs;
			std::vector<PfAState> vWinStates;
			const bool ToFinish = (j == vChain.size() - 1);
			const int NodeBudget = pf_clamp(windowTicks * 4000, 20000, 120000);
			const int found = PfRefineWindowSearch(Context, vChain[i].Core, vChain[i].FreezeTime, vChain[i].Grounded, vChain[i].TickOffset,
				vChain[j].Core, vChain[j].FreezeTime, vChain[j].Grounded, ToFinish, NodeBudget, TickBudget,
				vWinInputs, vWinStates);
			if(found >= 0 && found < windowTicks && (int)vWinStates.size() == found)
			{
				std::vector<RefEnt> vNew;
				vNew.reserve(vWinStates.size());
				CCollision *pColl = Context.pSimWorld->Collision();
				for(size_t k = 0; k < vWinStates.size(); k++)
				{
					const CNetObj_PlayerInput &in = vWinInputs[k];
					RefEnt e;
					e.Core = vWinStates[k];
					e.FreezeTime = vChain[j].FreezeTime;
					e.Grounded = pColl ? pColl->IsOnGround(e.Core.Pos, CCharacterCore::PhysicalSize()) : false;
					e.Ticks = 1;
					const int dirIdx = in.m_Direction + 1;
					const int jump = in.m_Jump ? 1 : 0;
					int mode = 0;
					if(in.m_Hook)
					{
						const PfAState &Prev = (k == 0) ? vChain[i].Core : vWinStates[k - 1];
						mode = (Prev.HookState == HOOK_FLYING || Prev.HookState == HOOK_GRABBED) ? 1 : 2;
					}
					e.PrimIdx = 1 + (dirIdx | (jump << 2) | (mode << 3));
					e.AimX = in.m_TargetX;
					e.AimY = in.m_TargetY;
					e.TickOffset = 0;
					vNew.push_back(e);
				}
				vChain.erase(vChain.begin() + (i + 1), vChain.begin() + (j + 1));
				vChain.insert(vChain.begin() + (i + 1), vNew.begin(), vNew.end());
				SavedTicks += windowTicks - found;
				Improved = true;
			}
			i += 1;
		}
		if(!Improved)
			break; // fixpoint: a full pass without a strict improvement
		int Offset = 0;
		for(RefEnt &e : vChain)
		{
			e.TickOffset = Offset;
			Offset += e.Ticks;
		}
	}

	// Assemble + replay-verify the whole refined package.
	std::vector<CNetObj_PlayerInput> vInputs;
	int ChainTicks = 0;
	for(size_t k = 1; k < vChain.size(); k++)
	{
		const RefEnt &e = vChain[k];
		ChainTicks += e.Ticks;
		const int bits = e.PrimIdx - 1;
		const int dirIdx = bits & 3;
		const int jump = (bits >> 2) & 1;
		const int mode = (bits >> 3) & 3;
		CNetObj_PlayerInput in;
		mem_zero(&in, sizeof(in));
		in.m_Direction = dirIdx - 1;
		in.m_Jump = jump;
		in.m_Hook = (mode != 0) ? 1 : 0;
		in.m_TargetX = e.AimX;
		in.m_TargetY = e.AimY;
		const int Repeat = pf_max(1, e.Ticks);
		for(int t = 0; t < Repeat; t++)
			vInputs.push_back(in);
	}
	PfChunkResult res;
	if(PfSearchCancelled(Context) || vInputs.empty() ||
		!PfEvalSequence(Context, vChain[0].Core, vChain[0].FreezeTime, 0, vInputs, res, false) || !res.reachedFinish)
	{
		dbg_msg("pathfinder", "refinement discarded: replay verification failed");
		return false;
	}
	res.inputs.resize(res.traj.size() - 1);
	Result = std::move(res);
	dbg_msg("pathfinder", "refinement ok: %d ticks (saved %d, chunk path %d ticks)",
		(int)Result.inputs.size(), SavedTicks, ChainTicks);
	return true;
}

// =========================================================
// Worker thread
// =========================================================

bool CBotNet::PfSearchCancelled(const PfAStarRunContext &Context) const
{
	return (Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) ||
		(Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed));
}

namespace PfOrdinary
{
	using TClock = std::chrono::steady_clock;

	struct SMotion
	{
		CNetObj_CharacterCore m_Net{};
		vec2 m_Prev{};
		int m_JumpedTotal = 0;
		int m_Tick = 0;
		int m_Start = -1;
		int m_Finish = -1;
	};

	struct SAction
	{
		int16_t m_X = 0;
		int16_t m_Y = -1000;
		int8_t m_Direction = 0;
		uint8_t m_Jump = 0;
		uint8_t m_Hook = 0;

		CNetObj_PlayerInput Input(const CNetObj_PlayerInput &Counters) const
		{
			CNetObj_PlayerInput Input = Counters;
			Input.m_TargetX = m_X;
			Input.m_TargetY = m_Y;
			Input.m_Direction = m_Direction;
			Input.m_Jump = m_Jump;
			Input.m_Hook = m_Hook;
			Input.m_PlayerFlags = PLAYERFLAG_PLAYING;
			return Input;
		}
	};

	static vec2 Position(const SMotion &State) { return vec2(State.m_Net.m_X, State.m_Net.m_Y); }
	static vec2 Velocity(const SMotion &State) { return vec2(State.m_Net.m_VelX / 256.0f, State.m_Net.m_VelY / 256.0f); }

	static bool Cancelled(const CBotNet::PfAStarRunContext &Context)
	{
		return (Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) ||
		       (Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed)) ||
		       (Context.LivePrefix && Context.pOwner &&
			       (Context.pOwner->m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
				       Context.pOwner->m_RtPfFreshRootRequested.load(std::memory_order_relaxed)));
	}

	// A state represents the next server tile phase, before that phase's movement.
	// Finishing therefore consumes no extra input or movement tick.
	class CPhase
	{
		const CCollision &m_Collision;
		const unsigned char *m_pForbidden;
		const unsigned char *m_pFinish;
		const bool m_TargetValid;
		const vec2 m_TargetPoint;
		const float m_GoalRadius;

		bool Unsupported(int Index) const
		{
			return m_Collision.IsTeleport(Index) || m_Collision.IsEvilTeleport(Index) ||
			       m_Collision.IsCheckTeleport(Index) || m_Collision.IsCheckEvilTeleport(Index);
		}

	public:
		CPhase(const CCollision &Collision, const CBotNet::PfAStarRunContext &Context) :
			m_Collision(Collision), m_pForbidden(Context.pForbiddenGrid), m_pFinish(Context.TargetValid ? nullptr : Context.pCustomFinishGrid), m_TargetValid(Context.TargetValid), m_TargetPoint(Context.TargetPoint), m_GoalRadius(Context.GoalRadius)
		{
		}

		bool Corners(vec2 Pos, int Tile) const
		{
			constexpr float Delta = CCharacterCore::PhysicalSize() / 3.0f;
			for(float x : {-Delta, Delta})
				for(float y : {-Delta, Delta})
				{
					const int Index = m_Collision.GetPureMapIndex(Pos + vec2(x, y));
					if(m_Collision.GetTileIndex(Index) == Tile || m_Collision.GetFrontTileIndex(Index) == Tile)
						return true;
				}
			return false;
		}

		bool Apply(SMotion &State) const
		{
			if(State.m_Tick == std::numeric_limits<int>::max())
				return false;
			const vec2 Pos = Position(State);
			const int Width = m_Collision.GetWidth(), Height = m_Collision.GetHeight();
			if(Pos.x < -200 * 32.0f || Pos.y < -200 * 32.0f ||
				Pos.x > (Width + 200.0f) * 32 || Pos.y > (Height + 200.0f) * 32)
				return false;
			std::array<int, 256> aIndices;
			int Count = m_Collision.GetMapIndicesBuf(State.m_Prev, Pos, aIndices.data(), (int)aIndices.size());
			std::vector<int> Overflow;
			const int *pIndices = aIndices.data();
			if(Count < 0)
			{
				Overflow = m_Collision.GetMapIndices(State.m_Prev, Pos);
				Count = (int)Overflow.size();
				pIndices = Overflow.data();
			}
			if(Count == 0)
			{
				aIndices[0] = m_Collision.GetMapIndex(Pos);
				pIndices = aIndices.data();
				Count = 1;
			}
			bool Valid = false, Start = false, Finish = false, Hazard = false;
			for(int i = 0; i < Count; ++i)
			{
				const int Index = pIndices[i];
				if(Index < 0)
					continue;
				Valid = true;
				for(int Tile : {m_Collision.GetTileIndex(Index), m_Collision.GetFrontTileIndex(Index)})
				{
					Start |= Tile == TILE_START;
					Finish |= Tile == TILE_FINISH;
					Hazard |= Tile == TILE_FREEZE || Tile == TILE_DFREEZE || Tile == TILE_LFREEZE;
				}
				Hazard |= Unsupported(Index);
			}
			Start |= Valid && Corners(Pos, TILE_START);
			Finish |= Valid && Corners(Pos, TILE_FINISH);
			// Painted masks also apply in plain air, where GetMapIndex returns -1.
			if(m_pFinish)
				Finish = PfLineTouchesForbidden(m_pFinish, Width, Height, State.m_Prev, Pos);
			if(m_TargetValid)
				Finish = distance(Pos, m_TargetPoint) <= m_GoalRadius;
			if(Start)
				State.m_Start = State.m_Tick + 1;
			if(Finish)
				State.m_Finish = State.m_Tick + 1;
			return !Hazard && !Corners(Pos, TILE_DEATH) &&
			       !Unsupported(m_Collision.GetPureMapIndex(Pos)) &&
			       !PfLineTouchesForbidden(m_pForbidden, Width, Height, State.m_Prev, Pos);
		}
	};

	struct SSample
	{
		CNetObj_CharacterCore m_Net{};
		int m_JumpedTotal = 0;
	};

	static bool SameSample(const SSample &A, const SSample &B)
	{
		const auto &X = A.m_Net;
		const auto &Y = B.m_Net;
		return X.m_X == Y.m_X && X.m_Y == Y.m_Y && X.m_VelX == Y.m_VelX && X.m_VelY == Y.m_VelY &&
		       X.m_HookState == Y.m_HookState && X.m_HookTick == Y.m_HookTick &&
		       X.m_HookX == Y.m_HookX && X.m_HookY == Y.m_HookY && X.m_HookDx == Y.m_HookDx && X.m_HookDy == Y.m_HookDy &&
		       X.m_HookedPlayer == Y.m_HookedPlayer && X.m_Jumped == Y.m_Jumped &&
		       X.m_Direction == Y.m_Direction && X.m_Angle == Y.m_Angle && A.m_JumpedTotal == B.m_JumpedTotal;
	}

	static bool Capture(CGameWorld &World, int LocalID, SMotion &State)
	{
		CCharacter *pCharacter = World.GetCharacterById(LocalID);
		if(!pCharacter)
			return false;
		const CCharacterCore &Core = *pCharacter->Core();
		if(pCharacter->m_FreezeTime != 0 || Core.m_IsInFreeze || Core.m_DeepFrozen || Core.m_LiveFrozen || Core.m_NewHook)
			return false;
		Core.Write(&State.m_Net);
		State.m_Prev = pCharacter->m_PrevPos;
		State.m_JumpedTotal = Core.m_JumpedTotal;
		return Core.m_Pos == Position(State) && pCharacter->m_Pos == Core.m_Pos;
	}

	// All physical steps use the existing prediction world. SMotion is only a
	// search key and race-clock projection; it is never used to restore physics.
	class CNativeSimulation
	{
		CGameWorld m_World;
		const CBotNet::PfAStarRunContext &m_Context;
		const int m_RootInputCount;

	public:
		CNativeSimulation(const CBotNet::PfAStarRunContext &Context, int RootInputCount) :
			m_Context(Context), m_RootInputCount(RootInputCount)
		{
		}

		bool Restore(const CGameWorld &Parent)
		{
			return m_Context.FastSim ? m_World.RestoreWorldForSimulation(Parent) :
						   m_World.CopyWorldForSimulation(Parent);
		}
		CGameWorld &World() { return m_World; }

		bool Step(SMotion &State, const CNetObj_PlayerInput &Input)
		{
			CCharacter *pCharacter = m_World.GetCharacterById(m_Context.LocalID);
			if(!pCharacter || State.m_Finish >= 0 || m_World.GameTick() == std::numeric_limits<int>::max() ||
				State.m_Tick >= std::numeric_limits<int>::max() - 1 ||
				(int64_t)m_RootInputCount + State.m_Tick >= std::numeric_limits<int>::max())
				return false;
			const CCharacterCore &Core = *pCharacter->Core();
			if(Input.m_Hook && (Core.m_HookState == HOOK_FLYING || Core.m_HookState == HOOK_GRABBED) &&
				Core.m_HookTick == std::numeric_limits<int>::max())
				return false;
			if(Input.m_Jump && !(Core.m_Jumped & 3) &&
				Core.m_JumpedTotal == std::numeric_limits<int>::max() &&
				!m_World.Collision()->IsOnGround(Core.m_Pos, CCharacterCore::PhysicalSize()))
				return false;
			if(m_Context.LivePrefix && m_Context.pRtExternalInputs)
			{
				const auto &External = *m_Context.pRtExternalInputs;
				const int NextTick = m_World.GameTick() + 1;
				const auto HeldEnd = std::lower_bound(External.begin(), External.end(), 0,
					[](const auto &Entry, int Tick) { return Entry.Tick < Tick; });
				const auto RemoteBegin = std::lower_bound(HeldEnd, External.end(), NextTick,
					[](const auto &Entry, int Tick) { return Entry.Tick < Tick; });
				auto Dispatch = [&](bool Direct) {
					auto Apply = [&](int ID, const CNetObj_PlayerInput &Value) {
						if(CCharacter *pOther = m_World.GetCharacterById(ID))
						{
							if(Direct)
								pOther->OnDirectInput(&Value);
							else
								pOther->OnPredictedInput(&Value);
						}
					};
					bool LocalApplied = false;
					for(auto It = External.begin(); It != HeldEnd; ++It)
					{
						if(!LocalApplied && m_Context.LocalID < It->ClientId)
						{
							Apply(m_Context.LocalID, Input);
							LocalApplied = true;
						}
						Apply(It->ClientId, It->Input);
					}
					if(!LocalApplied)
						Apply(m_Context.LocalID, Input);
					for(auto It = RemoteBegin; It != External.end() && It->Tick == NextTick; ++It)
						Apply(It->ClientId, It->Input);
				};
				Dispatch(true);
				++m_World.m_GameTick;
				Dispatch(false);
			}
			else
			{
				pCharacter->OnDirectInput(&Input);
				++m_World.m_GameTick;
				pCharacter->OnPredictedInput(&Input);
			}
			m_World.Tick();
			++State.m_Tick;
			if(!Capture(m_World, m_Context.LocalID, State))
				return false;
			return CPhase(*m_World.Collision(), m_Context).Apply(State);
		}

		std::shared_ptr<CGameWorld> Snapshot()
		{
			auto pWorld = std::make_shared<CGameWorld>();
			return pWorld->CopyWorldForSimulation(m_World) ? pWorld : nullptr;
		}
	};

	// Eight-neighbour distance map and local interpolation from the supplied
	// prototype. This guide is independent of the legacy tab/RT flow fields.
	class CGuide
	{
		int m_Width;
		int m_Height;
		bool m_HasGoal = false;
		std::vector<float> m_vDistance;
		std::vector<uint8_t> m_vOpen;
		const bool m_TargetValid;
		const vec2 m_TargetPoint;
		const float m_GoalRadius;
		static constexpr float CELL = 32.0f;

		bool TargetCell(int x, int y) const
		{
			const vec2 Nearest(std::clamp(m_TargetPoint.x, x * CELL, (x + 1) * CELL),
				std::clamp(m_TargetPoint.y, y * CELL, (y + 1) * CELL));
			return distance(Nearest, m_TargetPoint) <= m_GoalRadius;
		}

	public:
		CGuide(const CCollision &Collision, const CBotNet::PfAStarRunContext &Context) :
			m_Width(Collision.GetWidth()), m_Height(Collision.GetHeight()), m_TargetValid(Context.TargetValid), m_TargetPoint(Context.TargetPoint), m_GoalRadius(Context.GoalRadius)
		{
			m_vDistance.assign((size_t)m_Width * m_Height, 1e20f);
			m_vOpen.assign(m_vDistance.size(), 0);
			using TItem = std::pair<float, int>;
			std::priority_queue<TItem, std::vector<TItem>, std::greater<TItem>> Queue;
			for(int y = 0; y < m_Height; ++y)
				for(int x = 0; x < m_Width; ++x)
				{
					const int Index = y * m_Width + x;
					const int Game = Collision.GetTileIndex(Index), Front = Collision.GetFrontTileIndex(Index);
					const auto Block = [](int Tile) {
						return Tile == TILE_SOLID || Tile == TILE_NOHOOK || Tile == TILE_FREEZE ||
						       Tile == TILE_DFREEZE || Tile == TILE_LFREEZE || Tile == TILE_DEATH;
					};
					m_vOpen[Index] = !Block(Game) && !Block(Front) &&
							 (!Context.pForbiddenGrid || !Context.pForbiddenGrid[Index]);
					const bool Goal = m_TargetValid             ? TargetCell(x, y) :
							  Context.pCustomFinishGrid ? Context.pCustomFinishGrid[Index] != 0 :
										      Game == TILE_FINISH || Front == TILE_FINISH;
					if(m_vOpen[Index] && Goal)
					{
						m_HasGoal = true;
						const float Distance = m_TargetValid ?
									       std::max(distance(vec2(x * CELL + CELL / 2, y * CELL + CELL / 2), m_TargetPoint) - m_GoalRadius, 0.0f) :
									       0.0f;
						m_vDistance[Index] = Distance;
						Queue.emplace(Distance, Index);
					}
				}
			while(!Queue.empty() && !Cancelled(Context))
			{
				const auto [Distance, Index] = Queue.top();
				Queue.pop();
				if(Distance != m_vDistance[Index])
					continue;
				const int x = Index % m_Width, y = Index / m_Width;
				for(int dy = -1; dy <= 1; ++dy)
					for(int dx = -1; dx <= 1; ++dx)
					{
						if((dx == 0 && dy == 0) || x + dx < 0 || x + dx >= m_Width || y + dy < 0 || y + dy >= m_Height)
							continue;
						const int NextIndex = Index + dy * m_Width + dx;
						if(!m_vOpen[NextIndex] || (dx && dy && (!m_vOpen[Index + dx] || !m_vOpen[Index + dy * m_Width])))
							continue;
						const float Next = Distance + CELL * ((dx && dy) ? 1.41421356237f : 1.0f);
						if(Next < m_vDistance[NextIndex])
						{
							m_vDistance[NextIndex] = Next;
							Queue.emplace(Next, NextIndex);
						}
					}
			}
		}

		bool HasGoal() const { return m_HasGoal; }

		float Distance(vec2 Pos) const
		{
			const int x = std::clamp((int)(Pos.x / CELL), 0, m_Width - 1);
			const int y = std::clamp((int)(Pos.y / CELL), 0, m_Height - 1);
			if(m_TargetValid && m_vOpen[y * m_Width + x] && TargetCell(x, y))
				return std::max(distance(Pos, m_TargetPoint) - m_GoalRadius, 0.0f);
			const float Center = m_vDistance[y * m_Width + x];
			float Result = 1e20f;
			for(int dy = -1; dy <= 1; ++dy)
				for(int dx = -1; dx <= 1; ++dx)
				{
					const int xx = x + dx, yy = y + dy;
					if(xx < 0 || yy < 0 || xx >= m_Width || yy >= m_Height)
						continue;
					const float Distance = m_vDistance[yy * m_Width + xx];
					if(Distance > Center + CELL * 2 || Distance >= 1e19f)
						continue;
					const vec2 CenterPos(xx * CELL + CELL / 2, yy * CELL + CELL / 2);
					Result = std::min(Result, Distance + distance(CenterPos, Pos));
				}
			return Result;
		}

		vec2 Flow(vec2 Pos) const
		{
			const int x = std::clamp((int)(Pos.x / CELL), 0, m_Width - 1);
			const int y = std::clamp((int)(Pos.y / CELL), 0, m_Height - 1);
			if(m_TargetValid && m_vOpen[y * m_Width + x] && TargetCell(x, y))
			{
				const vec2 Delta = m_TargetPoint - Pos;
				return length(Delta) > 0.01f ? normalize(Delta) : vec2(0, 0);
			}
			float Best = m_vDistance[y * m_Width + x];
			vec2 Target(x * CELL + CELL / 2, y * CELL + CELL / 2);
			for(int dy = -1; dy <= 1; ++dy)
				for(int dx = -1; dx <= 1; ++dx)
				{
					const int xx = x + dx, yy = y + dy;
					if(xx < 0 || yy < 0 || xx >= m_Width || yy >= m_Height ||
						(dx && dy && (!m_vOpen[y * m_Width + xx] || !m_vOpen[yy * m_Width + x])))
						continue;
					if(m_vDistance[yy * m_Width + xx] < Best)
					{
						Best = m_vDistance[yy * m_Width + xx];
						Target = vec2(xx * CELL + CELL / 2, yy * CELL + CELL / 2);
					}
				}
			const vec2 Delta = Target - Pos;
			return length(Delta) > 0.01f ? normalize(Delta) : vec2(0, 0);
		}
	};

	struct SKey
	{
		std::array<int, 13> m_a{};
		bool operator==(const SKey &Other) const { return m_a == Other.m_a; }
	};

	struct SKeyHash
	{
		size_t operator()(const SKey &Key) const
		{
			uint64_t Hash = 0xCBF29CE484222325ull;
			for(int Value : Key.m_a)
			{
				Hash ^= (uint32_t)Value;
				Hash *= 0x100000001B3ull;
			}
			return (size_t)Hash;
		}
	};

	static SKey Key(const SMotion &State)
	{
		const auto &Net = State.m_Net;
		const auto Quantize = [](int Value, int Step) { return (int)std::floor((double)Value / Step + 0.5); };
		SKey Key;
		Key.m_a = {Quantize(Net.m_X, 6), Quantize(Net.m_Y, 6), Quantize(Net.m_VelX, 3 * 256), Quantize(Net.m_VelY, 3 * 256),
			Net.m_Jumped, State.m_JumpedTotal, Net.m_HookState,
			Net.m_HookState > HOOK_IDLE ? Quantize(Net.m_HookX - Net.m_X, 8) : 0,
			Net.m_HookState > HOOK_IDLE ? Quantize(Net.m_HookY - Net.m_Y, 8) : 0,
			Net.m_HookState == HOOK_FLYING ? Quantize(Net.m_HookDx, 32) : 0,
			Net.m_HookState == HOOK_FLYING ? Quantize(Net.m_HookDy, 32) : 0,
			Net.m_HookState == HOOK_FLYING ? Net.m_HookTick / 4 : 0, State.m_Start >= 0};
		return Key;
	}

	struct SRecord
	{
		int m_Parent = -1;
		SAction m_Action;
		uint8_t m_Hold = 0;
		std::array<SSample, 5> m_aSamples;
	};

	struct SFront
	{
		SMotion m_State;
		SKey m_Key;
		float m_Rank = 0;
		float m_Cost = 0;
		int m_Record = 0;
		std::shared_ptr<CGameWorld> m_pWorld;
	};

	struct SFrontCompare
	{
		bool operator()(const SFront &A, const SFront &B) const
		{
			if(A.m_Rank != B.m_Rank)
				return A.m_Rank < B.m_Rank;
			return A.m_Record < B.m_Record;
		}
	};

	static std::vector<SAction> Actions(const SMotion &State, const CCollision &Collision)
	{
		std::vector<SAction> Out;
		std::vector<std::pair<int, int>> Aims;
		const auto &Net = State.m_Net;
		if(Net.m_HookState == HOOK_GRABBED || Net.m_HookState == HOOK_FLYING)
			Aims.emplace_back(0, -1000);
		else
		{
			const vec2 Pos = Position(State);
			for(int i = 0; i < 36; ++i)
			{
				const float Angle = i * 2.0f * pi / 36;
				const int x = round_to_int(std::cos(Angle) * 1000);
				const int y = round_to_int(std::sin(Angle) * 1000);
				const vec2 Direction = normalize(vec2(x, y));
				vec2 Hit;
				const int Tile = Collision.IntersectLineTeleHook(Pos + Direction * 42.0f, Pos + Direction * 380.0f, &Hit, nullptr);
				if(Tile != 0 && Tile != TILE_NOHOOK && Tile != TILE_TELEINHOOK)
					Aims.emplace_back(x, y);
			}
		}
		const bool JumpPossible = !(Net.m_Jumped & 1) &&
					  (!(Net.m_Jumped & 2) || Collision.IsOnGround(Position(State), CCharacterCore::PhysicalSize()));
		for(int Direction : {-1, 0, 1})
			for(int Jump = 0; Jump <= (JumpPossible ? 1 : 0); ++Jump)
			{
				SAction Base;
				Base.m_Direction = (int8_t)Direction;
				Base.m_Jump = (uint8_t)Jump;
				Out.push_back(Base);
				if(Net.m_HookState == HOOK_IDLE || Net.m_HookState == HOOK_GRABBED || Net.m_HookState == HOOK_FLYING)
					for(auto [x, y] : Aims)
					{
						SAction Hook = Base;
						Hook.m_Hook = 1;
						Hook.m_X = (int16_t)x;
						Hook.m_Y = (int16_t)y;
						Out.push_back(Hook);
					}
			}
		return Out;
	}

	struct SChild
	{
		SMotion m_State;
		std::array<SSample, 5> m_aSamples;
		std::shared_ptr<CGameWorld> m_pWorld;
		int m_Hold = 0;
		bool m_Valid = false;
	};

	// Persistent helpers evaluate one parent's numbered actions. Each helper
	// restores the complete parent world into its own scratch world. The only
	// frontier/history writer is the coordinator, after the batch barrier.
	class CNativePool
	{
		const CBotNet::PfAStarRunContext &m_Context;
		const CNetObj_PlayerInput m_Counters;
		std::vector<std::unique_ptr<CNativeSimulation>> m_vWorkers;
		std::vector<std::thread> m_vThreads;
		std::vector<SChild> m_vResults;
		std::mutex m_Mutex;
		std::condition_variable m_Start;
		std::condition_variable m_Done;
		uint64_t m_Generation = 0;
		bool m_Stop = false;
		int m_Remaining = 0;
		const SFront *m_pParent = nullptr;
		const std::vector<SAction> *m_pActions = nullptr;

		void Evaluate(int Worker)
		{
			CNativeSimulation &Simulation = *m_vWorkers[Worker];
			for(size_t Index = Worker; Index < m_pActions->size(); Index += m_vWorkers.size())
			{
				SChild &Child = m_vResults[Index];
				if(Cancelled(m_Context) || !Simulation.Restore(*m_pParent->m_pWorld))
					continue;
				Child.m_State = m_pParent->m_State;
				const CNetObj_PlayerInput Input = (*m_pActions)[Index].Input(m_Counters);
				Child.m_Valid = true;
				for(int Tick = 0; Tick < 5; ++Tick)
				{
					const SMotion Before = Child.m_State;
					if(Cancelled(m_Context) || !Simulation.Step(Child.m_State, Input))
					{
						Child.m_Valid = false;
						break;
					}
					Child.m_aSamples[Child.m_Hold++] = {Child.m_State.m_Net, Child.m_State.m_JumpedTotal};
					if(Child.m_State.m_Finish >= 0)
						break;
					const auto &A = Before.m_Net;
					const auto &B = Child.m_State.m_Net;
					const bool Attach = A.m_HookState == HOOK_FLYING && B.m_HookState == HOOK_GRABBED;
					const bool Side = A.m_HookState == HOOK_GRABBED && B.m_HookState == HOOK_GRABBED &&
							  ((A.m_HookX - A.m_X) < 0) != ((B.m_HookX - B.m_X) < 0);
					const bool Released = (A.m_HookState != HOOK_IDLE && B.m_HookState == HOOK_IDLE) ||
							      ((A.m_Jumped & 1) && !(B.m_Jumped & 1));
					const bool JumpFired = !(A.m_Jumped & 1) && (B.m_Jumped & 1);
					if(Attach || Side || Released || JumpFired || ((A.m_Jumped & 2) && !(B.m_Jumped & 2)))
						break;
				}
				if(Child.m_Valid)
				{
					Child.m_pWorld = Simulation.Snapshot();
					Child.m_Valid = Child.m_pWorld != nullptr;
				}
				else
					Child.m_Valid = false;
			}
		}

		void Work(int Worker)
		{
			uint64_t Generation = 0;
			std::unique_lock<std::mutex> Lock(m_Mutex);
			for(;;)
			{
				m_Start.wait(Lock, [&] { return m_Stop || m_Generation != Generation; });
				if(m_Stop)
					return;
				Generation = m_Generation;
				Lock.unlock();
				Evaluate(Worker);
				Lock.lock();
				if(--m_Remaining == 0)
					m_Done.notify_one();
			}
		}

	public:
		CNativePool(const CBotNet::PfAStarRunContext &Context, const CNetObj_PlayerInput &Counters, int RootInputCount) :
			m_Context(Context), m_Counters(Counters)
		{
			const int Count = pf_clamp(Context.Threads, 1, 32);
			m_vWorkers.reserve(Count);
			m_vThreads.reserve(Count - 1);
			for(int Worker = 0; Worker < Count; ++Worker)
				m_vWorkers.push_back(std::make_unique<CNativeSimulation>(Context, RootInputCount));
			for(int Worker = 1; Worker < Count; ++Worker)
				m_vThreads.emplace_back(&CNativePool::Work, this, Worker);
		}

		~CNativePool()
		{
			{
				std::lock_guard<std::mutex> Lock(m_Mutex);
				m_Stop = true;
			}
			m_Start.notify_all();
			for(auto &Thread : m_vThreads)
				Thread.join();
		}

		bool Run(const SFront &Parent, const std::vector<SAction> &Actions)
		{
			m_vResults.clear();
			m_vResults.resize(Actions.size());
			if(m_vThreads.empty())
			{
				m_pParent = &Parent;
				m_pActions = &Actions;
				Evaluate(0);
				return !Cancelled(m_Context);
			}
			{
				std::lock_guard<std::mutex> Lock(m_Mutex);
				m_pParent = &Parent;
				m_pActions = &Actions;
				m_Remaining = (int)m_vThreads.size();
				++m_Generation;
			}
			m_Start.notify_all();
			Evaluate(0);
			std::unique_lock<std::mutex> Lock(m_Mutex);
			m_Done.wait(Lock, [&] { return m_Remaining == 0; });
			return !Cancelled(m_Context);
		}

		SChild &Result(size_t Index) { return m_vResults[Index]; }
	};

	static bool BuildChain(const std::vector<SRecord> &History, int Endpoint, std::vector<int> &Chain)
	{
		Chain.clear();
		for(int Index = Endpoint; Index > 0;)
		{
			if(Index >= (int)History.size() || History[Index].m_Parent < 0 || History[Index].m_Parent >= Index)
				return false;
			Chain.push_back(Index);
			Index = History[Index].m_Parent;
		}
		std::reverse(Chain.begin(), Chain.end());
		return true;
	}

	static bool MatchesPrefix(const std::vector<SRecord> &History, int Endpoint, const CNetObj_PlayerInput &Counters,
		const std::vector<CNetObj_PlayerInput> &Prefix, std::vector<int> &Chain)
	{
		if(Prefix.empty())
			return true;
		if(!BuildChain(History, Endpoint, Chain))
			return false;
		size_t Tick = 0;
		for(int Index : Chain)
		{
			const SRecord &Record = History[Index];
			if(Record.m_Hold == 0 || Record.m_Hold > 5)
				return false;
			const CNetObj_PlayerInput Input = Record.m_Action.Input(Counters);
			for(int I = 0; I < Record.m_Hold && Tick < Prefix.size(); ++I, ++Tick)
				if(!PfNativeSameInput(Input, Prefix[Tick]))
					return false;
			if(Tick == Prefix.size())
				return true;
		}
		return false;
	}

	static bool SamePrng(const CGameWorld &A, const CGameWorld &B)
	{
		if(!A.m_Core.m_pPrng || !B.m_Core.m_pPrng)
			return A.m_Core.m_pPrng == B.m_Core.m_pPrng;
		const auto X = A.m_Core.m_pPrng->SaveState();
		const auto Y = B.m_Core.m_pPrng->SaveState();
		return X.m_State == Y.m_State && X.m_Increment == Y.m_Increment && X.m_Seeded == Y.m_Seeded;
	}

	// Ordinary Stop retains its incumbent through the acceptance replay. RT
	// cancellation invalidates the root, so its replay must stop immediately.
	static bool Verify(const CBotNet::PfAStarRunContext &Context, const CGameWorld &RootWorld,
		const SMotion &Root, const CNetObj_PlayerInput &Counters, int RootInputCount, const std::vector<SRecord> &History,
		int Endpoint, const SMotion &End, const CGameWorld &EndWorld, PfChunkResult &Out)
	{
		std::vector<int> Chain;
		if((Context.LivePrefix && Cancelled(Context)) || !BuildChain(History, Endpoint, Chain))
			return false;
		CNativeSimulation Replay(Context, RootInputCount);
		if((Context.LivePrefix && Cancelled(Context)) || !Replay.Restore(RootWorld))
			return false;
		SMotion Actual;
		if(!Capture(Replay.World(), Context.LocalID, Actual) ||
			!CPhase(*Replay.World().Collision(), Context).Apply(Actual) ||
			!SameSample({Root.m_Net, Root.m_JumpedTotal}, {Actual.m_Net, Actual.m_JumpedTotal}) ||
			Actual.m_Prev != Root.m_Prev || Actual.m_Start != Root.m_Start || Actual.m_Finish != Root.m_Finish)
			return false;
		PfChunkResult Verified;
		Verified.traj.push_back(Position(Actual));
		const int RootAttack = Replay.World().GetCharacterById(Context.LocalID)->GetAttackTick();
		for(int Index : Chain)
		{
			const SRecord &Record = History[Index];
			if(Record.m_Hold == 0 || Record.m_Hold > 5)
				return false;
			const CNetObj_PlayerInput Input = Record.m_Action.Input(Counters);
			for(int Tick = 0; Tick < Record.m_Hold; ++Tick)
			{
				const int PreviousHookState = Actual.m_Net.m_HookState;
				if((Context.LivePrefix && Cancelled(Context)) || !Replay.Step(Actual, Input) ||
					!SameSample(Record.m_aSamples[Tick], {Actual.m_Net, Actual.m_JumpedTotal}) ||
					Replay.World().GameTick() != (int64_t)Context.SimStartTick + Actual.m_Tick)
					return false;
				CCharacter *pCharacter = Replay.World().GetCharacterById(Context.LocalID);
				if(!pCharacter || pCharacter->GetAttackTick() != RootAttack)
					return false;
				Verified.inputs.push_back(Input);
				Verified.traj.push_back(pCharacter->m_Pos);
				if(Context.LivePrefix)
				{
					const CCharacterCore &Core = *pCharacter->Core();
					Verified.states.push_back({Core.m_Pos, Core.m_Vel, Core.m_HookPos, Core.m_HookDir,
						Core.m_HookState, Core.m_HookTick, Core.m_Jumped, Core.m_JumpedTotal});
					Verified.freezes.push_back(pCharacter->m_FreezeTime);
				}
				if(PreviousHookState != HOOK_GRABBED && Actual.m_Net.m_HookState == HOOK_GRABBED)
				{
					Verified.hookSegs.push_back({pCharacter->m_Pos, pCharacter->Core()->m_HookPos});
					if(Context.LivePrefix)
						Verified.hookTicks.push_back((int)Verified.inputs.size() - 1);
				}
			}
		}
		if(!SameSample({End.m_Net, End.m_JumpedTotal}, {Actual.m_Net, Actual.m_JumpedTotal}) ||
			Actual.m_Tick != End.m_Tick || Actual.m_Prev != End.m_Prev ||
			Actual.m_Start != End.m_Start || Actual.m_Finish != End.m_Finish ||
			Replay.World().GameTick() != EndWorld.GameTick() || !SamePrng(Replay.World(), EndWorld))
			return false;
		CCharacter *pCharacter = Replay.World().GetCharacterById(Context.LocalID);
		const CCharacterCore &Core = *pCharacter->Core();
		Verified.reachedFinish = Actual.m_Finish >= 0;
		Verified.ticksSimulated = Actual.m_Tick;
		Verified.endFreezeTime = pCharacter->m_FreezeTime;
		Verified.endPos = Core.m_Pos;
		Verified.endVel = Core.m_Vel;
		Verified.endHookState = Core.m_HookState;
		Verified.endHookPos = Core.m_HookPos;
		Verified.endHookDir = Core.m_HookDir;
		Verified.endHookTick = Core.m_HookTick;
		Verified.endJumped = Core.m_Jumped;
		Verified.endJumpedTotal = Core.m_JumpedTotal;
		if(Context.LivePrefix && Cancelled(Context))
			return false;
		Out = std::move(Verified);
		return true;
	}
} // namespace PfOrdinary

bool CBotNet::PfRunOrdinarySearch(PfAStarRunContext &Context, PfChunkResult &Refined)
{
	using namespace PfOrdinary;
	Refined = PfChunkResult{};
	Context.GoalIdx = -1;
	if(Context.ExactGoal || !Context.pBaseWorld || Context.LocalID < 0 || Context.LocalID >= MAX_CLIENTS ||
		!Context.pDataMutex || !Context.pSearch || !Context.pExpandCount || !Context.pBestH || !Context.pRootH)
		return false;
	uint64_t RtEpoch = 0;
	bool RtFailed = false;
	if(Context.LivePrefix && Context.pOwner)
	{
		std::lock_guard<std::mutex> Lock(Context.pOwner->m_RtPfDataMutex);
		if(Cancelled(Context) || Context.pOwner->m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
			Context.pOwner->m_RtPfFreshRootRequested.load(std::memory_order_relaxed) ||
			Context.SimStartTick != Context.pOwner->m_RtPfAnchorTick)
			return false;
		RtEpoch = Context.pOwner->m_RtPfEpoch;
	}
	if(Context.LivePrefix && Context.pRtExternalInputs)
	{
		const SRtPfExternalInput *pPrevious = nullptr;
		std::array<bool, MAX_CLIENTS> aHeld{};
		for(const SRtPfExternalInput &Entry : *Context.pRtExternalInputs)
		{
			const bool Ordered = !pPrevious || Entry.Tick > pPrevious->Tick ||
					     (Entry.Tick == pPrevious->Tick && Entry.ClientId > pPrevious->ClientId);
			if(Entry.ClientId < 0 || Entry.ClientId >= MAX_CLIENTS || Entry.ClientId == Context.LocalID || Entry.Tick < -1 ||
				!Ordered || (Entry.Tick >= 0 && aHeld[Entry.ClientId]))
				return false;
			if(Entry.Tick == -1)
				aHeld[Entry.ClientId] = true;
			pPrevious = &Entry;
		}
	}
	auto Publish = [&](const std::vector<vec2> &Path, const std::vector<PfHookSeg> &Segments) {
		if(Context.LivePrefix && Cancelled(Context))
			return;
		std::lock_guard<std::mutex> Lock(*Context.pDataMutex);
		if(Context.LivePrefix && Cancelled(Context))
			return;
		if(Context.LegacyPreview)
		{
			m_PfVPath = Path;
			m_PfVHookSegs = Segments;
		}
		if(Context.pPreviewPath)
		{
			if(Context.pPreviewMutex && Context.pPreviewMutex != Context.pDataMutex)
			{
				std::lock_guard<std::mutex> PreviewLock(*Context.pPreviewMutex);
				*Context.pPreviewPath = Path;
			}
			else
				*Context.pPreviewPath = Path;
		}
	};
	{
		std::lock_guard<std::mutex> Lock(*Context.pDataMutex);
		PfNodeStoreReset(*Context.pSearch);
		*Context.pExpandCount = 0;
		Context.pBestH->store(1e20f, std::memory_order_relaxed);
		*Context.pRootH = 1e20f;
	}
	Publish({}, {});
	if(Cancelled(Context))
		return false;
	const auto Began = TClock::now();
	auto pRootWorld = std::make_shared<CGameWorld>();
	if(!pRootWorld->CopyWorldForSimulation(*Context.pBaseWorld))
		return false;
	CCharacter *pRootCharacter = pRootWorld->GetCharacterById(Context.LocalID);
	const CCollision *pCollision = pRootWorld->Collision();
	if(!pRootCharacter || !pCollision || pCollision->GetWidth() <= 0 || pCollision->GetHeight() <= 0 ||
		pCollision->GetWidth() > std::numeric_limits<int>::max() / pCollision->GetHeight() ||
		pRootWorld->GameTick() != Context.SimStartTick)
		return false;
	if((Context.pForbiddenGrid || (!Context.TargetValid && Context.pCustomFinishGrid)) &&
		(Context.MapWidth != pCollision->GetWidth() || Context.MapHeight != pCollision->GetHeight()))
		return false;
	const CCharacterCore &Core = *pRootCharacter->Core();
	const auto Finite = [](vec2 Value) {
		return std::isfinite(Value.x) && std::isfinite(Value.y) && std::abs(Value.x) < 1e7f && std::abs(Value.y) < 1e7f;
	};
	if(Context.TargetValid && (!Finite(Context.TargetPoint) || !std::isfinite(Context.GoalRadius) ||
					  Context.GoalRadius < 0.0f || Context.GoalRadius >= 1e7f))
		return false;
	if(!Finite(Core.m_Pos) || !Finite(Core.m_Vel) || !Finite(Core.m_HookPos) || !Finite(Core.m_HookDir) ||
		!Finite(pRootCharacter->m_PrevPos) || distance(pRootCharacter->m_PrevPos, Core.m_Pos) > 1000000.0f ||
		std::abs(Core.m_Vel.x) > 100000 || std::abs(Core.m_Vel.y) > 100000 ||
		std::abs(Core.m_HookDir.x) > 100000 || std::abs(Core.m_HookDir.y) > 100000 ||
		Core.m_ActiveWeapon < 0 || Core.m_ActiveWeapon >= NUM_WEAPONS ||
		Core.m_Jumps != 2 || Core.m_EndlessJump || Core.m_EndlessHook || Core.m_Super || Core.m_Invincible ||
		Core.m_Jetpack || Core.HookedPlayer() >= 0 || Core.m_ActiveWeapon == WEAPON_NINJA || Core.m_aWeapons[WEAPON_NINJA].m_Got ||
		pRootCharacter->m_FreezeTime != Context.RootFreeze || Core.m_Pos != Context.RootCore.Pos || Core.m_Vel != Context.RootCore.Vel ||
		Core.m_HookPos != Context.RootCore.HookPos || Core.m_HookDir != Context.RootCore.HookDir ||
		Core.m_HookTick != Context.RootCore.HookTick || Core.m_HookState != Context.RootCore.HookState ||
		Core.m_Jumped != Context.RootCore.Jumped || Core.m_JumpedTotal != Context.RootJumpedTotal)
		return false;
	CCharacterFullState RootCharacter;
	pRootCharacter->SaveFullState(&RootCharacter);
	if(RootCharacter.m_QueuedWeapon != -1)
		return false;
	CNetObj_PlayerInput Counters{};
	const auto &Latest = RootCharacter.m_LatestInput;
	// Releasing fire and holding weapon cycles must retain all six protocol bits.
	constexpr int CounterMask = 0x3f;
	Counters.m_Fire = ((Latest.m_Fire & CounterMask) + (Latest.m_Fire & 1)) & CounterMask;
	Counters.m_NextWeapon = Latest.m_NextWeapon & CounterMask;
	Counters.m_PrevWeapon = Latest.m_PrevWeapon & CounterMask;
	Counters.m_PlayerFlags = PLAYERFLAG_PLAYING;
	SMotion Root;
	if(!Capture(*pRootWorld, Context.LocalID, Root) || !CPhase(*pCollision, Context).Apply(Root))
		return false;
	Context.RootCore.JumpedTotal = Root.m_JumpedTotal;
	CGuide Guide(*pCollision, Context);
	if(!Guide.HasGoal() && Root.m_Finish < 0)
		return false;
	const auto Cost = [](const SMotion &State) { return (float)State.m_Tick; };
	const auto Rank = [&](const SMotion &State) {
		const vec2 Pos = Position(State);
		const float Distance = Guide.Distance(Pos);
		const float Projected = std::clamp(dot(Velocity(State), Guide.Flow(Pos)), -24.0f, 24.0f);
		return Cost(State) + 1.5f * (Distance - 16.0f * Projected) / 15.0f;
	};
	std::vector<SRecord> History(1);
	History.reserve(65536);
	std::unordered_map<SKey, float, SKeyHash> Best;
	Best.reserve(1000000);
	std::multiset<SFront, SFrontCompare> Frontier;
	Frontier.insert({Root, Key(Root), Rank(Root), Cost(Root), 0, pRootWorld});
	Best[Key(Root)] = Cost(Root);
	int Endpoint = 0;
	SMotion End = Root;
	auto pEndWorld = pRootWorld;
	bool Found = Root.m_Finish >= 0;
	int BestRace = Root.m_Start >= 0 && Found ? Root.m_Finish - Root.m_Start : std::numeric_limits<int>::max();
	float BestDistance = Guide.Distance(Position(Root));
	uint64_t Expanded = 0, ExpansionLimit = 600000;
	const int Effort = pf_clamp(Context.Effort, 0, 5);
	const int Performance = pf_clamp(Context.Performance, 1, 100);
	*Context.pRootH = BestDistance;
	Context.pBestH->store(BestDistance, std::memory_order_relaxed);
	auto Preview = [&]() {
		if(Context.LivePrefix)
		{
			PfChunkResult Verified;
			if(!Verify(Context, *pRootWorld, Root, Counters, RootCharacter.m_NumInputs, History, Endpoint, End, *pEndWorld, Verified))
				return;
			if(Context.pOwner)
				Context.pOwner->RtPfPublishVerifiedPrefix(Context, Verified);
			Publish(Verified.traj, Verified.hookSegs);
			return;
		}
		std::vector<int> Chain;
		if(!BuildChain(History, Endpoint, Chain))
			return;
		std::vector<vec2> Path{Position(Root)};
		std::vector<PfHookSeg> Segments;
		int PreviousHookState = Root.m_Net.m_HookState;
		for(int Index : Chain)
		{
			const SRecord &Record = History[Index];
			for(int Tick = 0; Tick < Record.m_Hold; ++Tick)
			{
				const auto &Net = Record.m_aSamples[Tick].m_Net;
				const vec2 Pos(Net.m_X, Net.m_Y);
				Path.push_back(Pos);
				if(PreviousHookState != HOOK_GRABBED && Net.m_HookState == HOOK_GRABBED)
					Segments.push_back({Pos, vec2(Net.m_HookX, Net.m_HookY)});
				PreviousHookState = Net.m_HookState;
			}
		}
		Publish(Path, Segments);
	};
	std::vector<CNetObj_PlayerInput> RequiredPrefix;
	std::vector<int> PrefixChain;
	bool PrefixInitialized = false;
	auto RtAbort = [&]() {
		RtFailed = true;
		if(Context.pOwner)
		{
			std::lock_guard<std::mutex> Lock(Context.pOwner->m_RtPfDataMutex);
			if(!Cancelled(Context) && !Context.pOwner->m_RtPfThreadCancel.load(std::memory_order_relaxed) &&
				RtEpoch == Context.pOwner->m_RtPfEpoch && Context.SimStartTick == Context.pOwner->m_RtPfAnchorTick)
				Context.pOwner->m_RtPfFreshRootRequested.store(true, std::memory_order_relaxed);
		}
		return false;
	};
	auto Compatible = [&](int Record, const SMotion &State) {
		return State.m_Tick >= 0 && (size_t)State.m_Tick >= RequiredPrefix.size() &&
		       MatchesPrefix(History, Record, Counters, RequiredPrefix, PrefixChain);
	};
	auto SyncRequiredPrefix = [&]() {
		if(!Context.LivePrefix || !Context.pOwner)
			return true;
		std::vector<CNetObj_PlayerInput> Required;
		bool Valid = true;
		{
			CBotNet &Owner = *Context.pOwner;
			std::lock_guard<std::mutex> Lock(Owner.m_RtPfDataMutex);
			if(Cancelled(Context) || Owner.m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
				Owner.m_RtPfFreshRootRequested.load(std::memory_order_relaxed) || RtEpoch != Owner.m_RtPfEpoch ||
				Context.SimStartTick != Owner.m_RtPfAnchorTick)
			{
				RtFailed = true;
				return false;
			}
			const int Played = Owner.m_RtPfPlayIdx;
			Valid = Owner.m_RtPfInputs.size() <= (size_t)std::numeric_limits<int>::max() &&
				Played >= 0 && (size_t)Played <= Owner.m_RtPfInputs.size();
			if(Valid)
			{
				const int Protected = Owner.m_RtPfReady ?
							      (int)std::min<int64_t>((int64_t)Owner.m_RtPfInputs.size(), (int64_t)Played + std::max(0, Context.RtCommitTicks)) :
							      Played;
				Required.assign(Owner.m_RtPfInputs.begin(), Owner.m_RtPfInputs.begin() + Protected);
			}
		}
		if(!Valid)
			return RtAbort();
		if(PrefixInitialized && Required.size() == RequiredPrefix.size() &&
			std::equal(Required.begin(), Required.end(), RequiredPrefix.begin(), PfNativeSameInput))
			return true;
		for(const CNetObj_PlayerInput &Input : Required)
		{
			SAction Action;
			Action.m_X = (int16_t)Input.m_TargetX;
			Action.m_Y = (int16_t)Input.m_TargetY;
			Action.m_Direction = (int8_t)Input.m_Direction;
			Action.m_Jump = (uint8_t)Input.m_Jump;
			Action.m_Hook = (uint8_t)Input.m_Hook;
			if(!PfNativeSameInput(Action.Input(Counters), Input))
				return RtAbort();
		}
		RequiredPrefix = std::move(Required);
		PrefixInitialized = true;
		for(auto It = Frontier.begin(); It != Frontier.end();)
		{
			if(!Compatible(It->m_Record, It->m_State))
				It = Frontier.erase(It);
			else
				++It;
		}
		const bool KeepEndpoint = Compatible(Endpoint, End);
		if(!KeepEndpoint)
		{
			if(Found)
				ExpansionLimit = 600000;
			Found = false;
			BestRace = std::numeric_limits<int>::max();
			Endpoint = -1;
			pEndWorld = pRootWorld;
		}
		if(Frontier.empty() && !Found)
		{
			CNativeSimulation Follow(Context, RootCharacter.m_NumInputs);
			if(Cancelled(Context) || !Follow.Restore(*pRootWorld))
				return RtAbort();
			SMotion State = Root;
			int Record = 0;
			for(const CNetObj_PlayerInput &Input : RequiredPrefix)
			{
				if(Cancelled(Context) || !Follow.Step(State, Input) || History.size() >= (size_t)std::numeric_limits<int>::max())
					return RtAbort();
				SAction Action;
				Action.m_X = (int16_t)Input.m_TargetX;
				Action.m_Y = (int16_t)Input.m_TargetY;
				Action.m_Direction = (int8_t)Input.m_Direction;
				Action.m_Jump = (uint8_t)Input.m_Jump;
				Action.m_Hook = (uint8_t)Input.m_Hook;
				std::array<SSample, 5> Samples{};
				Samples[0] = {State.m_Net, State.m_JumpedTotal};
				History.push_back({Record, Action, 1, Samples});
				Record = (int)History.size() - 1;
			}
			auto pWorld = Follow.Snapshot();
			if(!pWorld)
				return RtAbort();
			Frontier.insert({State, Key(State), Rank(State), Cost(State), Record, pWorld});
			Endpoint = Record;
			End = State;
			pEndWorld = std::move(pWorld);
			Found = State.m_Finish >= 0;
			BestRace = Found ? (!Context.TargetValid && State.m_Start >= 0 ? State.m_Finish - State.m_Start : State.m_Tick) :
					   std::numeric_limits<int>::max();
		}
		Best.clear();
		for(const SFront &Front : Frontier)
		{
			auto [It, Inserted] = Best.emplace(Front.m_Key, Front.m_Cost);
			if(!Inserted && Front.m_Cost < It->second)
				It->second = Front.m_Cost;
		}
		BestDistance = Endpoint >= 0 ? Guide.Distance(Position(End)) : 1e20f;
		for(const SFront &Front : Frontier)
		{
			const float Distance = Guide.Distance(Position(Front.m_State));
			if(!Found && (Endpoint < 0 || Distance < BestDistance))
			{
				Endpoint = Front.m_Record;
				End = Front.m_State;
				pEndWorld = Front.m_pWorld;
			}
			BestDistance = std::min(BestDistance, Distance);
		}
		Context.pBestH->store(BestDistance, std::memory_order_relaxed);
		Preview();
		return true;
	};
	if(!SyncRequiredPrefix())
		return false;
	if(!PrefixInitialized)
		Preview();
	// Join helpers before verifying or exposing the final package. Checkpoints
	// outside the bounded frontier are retained only for the current endpoint.
	if(!Found)
	{
		CNativePool Pool(Context, Counters, RootCharacter.m_NumInputs);
		bool Complete = false;
		while((!Frontier.empty() || (Context.LivePrefix && Context.pOwner)) && Expanded < ExpansionLimit && !Cancelled(Context))
		{
			if(!SyncRequiredPrefix() || Frontier.empty())
				break;
			if((Expanded & 127) == 0 && std::chrono::duration<double>(TClock::now() - Began).count() >= 90.0)
				break;
			const auto WorkBegan = Performance < 100 ? TClock::now() : TClock::time_point{};
			auto It = Frontier.begin();
			SFront Parent = *It;
			Frontier.erase(It);
			if(Context.LivePrefix && Context.pOwner && !Compatible(Parent.m_Record, Parent.m_State))
				continue;
			const auto BestIt = Best.find(Parent.m_Key);
			if(BestIt != Best.end() && BestIt->second < Parent.m_Cost - 0.001f)
				continue;
			++Expanded;
			*Context.pExpandCount = (int)Expanded;
			const auto CandidateActions = Actions(Parent.m_State, *Parent.m_pWorld->Collision());
			const bool BatchComplete = Pool.Run(Parent, CandidateActions);
			for(size_t Index = 0; Index < CandidateActions.size(); ++Index)
			{
				SChild &Child = Pool.Result(Index);
				if(!Child.m_Valid)
					continue;
				const float Distance = Guide.Distance(Position(Child.m_State));
				if(Child.m_State.m_Finish >= 0)
				{
					const int RaceTicks = !Context.TargetValid && Child.m_State.m_Start >= 0 ?
								      Child.m_State.m_Finish - Child.m_State.m_Start :
								      Child.m_State.m_Tick;
					if(!Found)
						ExpansionLimit = std::min(ExpansionLimit, Expanded + Expanded * Effort / 2);
					if(!Found || RaceTicks < BestRace)
					{
						History.push_back({Parent.m_Record, CandidateActions[Index], (uint8_t)Child.m_Hold, Child.m_aSamples});
						Endpoint = (int)History.size() - 1;
						End = Child.m_State;
						pEndWorld = std::move(Child.m_pWorld);
						BestRace = RaceTicks;
					}
					Found = true;
					if(Effort <= 0)
					{
						Complete = true;
						break;
					}
					continue;
				}
				if(Distance >= 1e19f)
					continue;
				const SKey ChildKey = Key(Child.m_State);
				const float ChildCost = Cost(Child.m_State);
				auto Existing = Best.find(ChildKey);
				if(Existing != Best.end() && Existing->second <= ChildCost)
					continue;
				const float ChildRank = Rank(Child.m_State);
				if(Frontier.size() >= 512 && ChildRank >= Frontier.rbegin()->m_Rank)
					continue;
				if(Existing == Best.end())
					Best.emplace(ChildKey, ChildCost);
				else
					Existing->second = ChildCost;
				History.push_back({Parent.m_Record, CandidateActions[Index], (uint8_t)Child.m_Hold, Child.m_aSamples});
				const int Record = (int)History.size() - 1;
				const auto Inserted = Frontier.insert({Child.m_State, ChildKey, ChildRank, ChildCost, Record, std::move(Child.m_pWorld)});
				if(Distance < BestDistance)
				{
					BestDistance = Distance;
					Context.pBestH->store(Distance, std::memory_order_relaxed);
					if(!Found)
					{
						Endpoint = Record;
						End = Child.m_State;
						pEndWorld = Inserted->m_pWorld;
					}
				}
				if(Frontier.size() > 512)
				{
					const auto Worst = std::prev(Frontier.end());
					const auto Entry = Best.find(Worst->m_Key);
					if(Entry != Best.end() && Entry->second == Worst->m_Cost)
						Best.erase(Entry);
					Frontier.erase(Worst);
				}
			}
			if(!SyncRequiredPrefix())
				break;
			if(Context.LivePrefix && !Found)
				Complete = false;
			if(Expanded <= 8 || (Expanded & 255) == 0 || Complete)
				Preview();
			if(Complete || !BatchComplete)
				break;
			if(Performance < 100)
			{
				const auto WorkEnded = TClock::now();
				const double WorkSeconds = std::chrono::duration<double>(WorkEnded - WorkBegan).count();
				const auto RestUntil = WorkEnded + std::chrono::duration<double>(WorkSeconds * (100 - Performance) / Performance);
				while(!Cancelled(Context) && TClock::now() < RestUntil &&
					std::chrono::duration<double>(TClock::now() - Began).count() < 90.0)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
	}
	for(;;)
	{
		if(!SyncRequiredPrefix() || RtFailed)
		{
			Refined = PfChunkResult{};
			return false;
		}
		const int VerifiedEndpoint = Endpoint;
		if(!Verify(Context, *pRootWorld, Root, Counters, RootCharacter.m_NumInputs, History, Endpoint, End, *pEndWorld, Refined))
		{
			if(Context.LivePrefix && Cancelled(Context))
			{
				Refined = PfChunkResult{};
				return false;
			}
			Publish({}, {});
			dbg_msg("pathfinder", "ordinary route rejected: full native replay differs from the search route");
			return false;
		}
		if(!Context.LivePrefix || !Context.pOwner)
			break;
		if(!SyncRequiredPrefix() || RtFailed)
		{
			Refined = PfChunkResult{};
			return false;
		}
		if(Endpoint == VerifiedEndpoint && Compatible(Endpoint, End))
			break;
		Refined = PfChunkResult{};
		if(std::chrono::duration<double>(TClock::now() - Began).count() >= 90.0)
			return RtAbort();
	}
	if(Context.LivePrefix && Cancelled(Context))
	{
		Refined = PfChunkResult{};
		return false;
	}
	Context.GoalIdx = Refined.reachedFinish ? 0 : -1;
	Publish(Refined.traj, Refined.hookSegs);
	if(Context.LivePrefix && Cancelled(Context))
	{
		Context.GoalIdx = -1;
		Refined = PfChunkResult{};
		return false;
	}
	dbg_msg("pathfinder", "ordinary search: %d threads, %llu expansions, %zu inputs, finish=%d, race=%.2f, generation=%.3f",
		pf_clamp(Context.Threads, 1, 32), (unsigned long long)Expanded, Refined.inputs.size(), Refined.reachedFinish,
		End.m_Start >= 0 && End.m_Finish >= 0 ? (End.m_Finish - End.m_Start) / 50.0 : -1.0,
		std::chrono::duration<double>(TClock::now() - Began).count());
	return Refined.reachedFinish;
}

bool CBotNet::PfRunSearch(PfAStarRunContext &Context, PfChunkResult &Refined)
{
	if(PfSearchCancelled(Context) || !PfAStarInit(Context))
	{
		dbg_msg("pathfinder", "A* init failed (no world snapshot, character or finish tiles)");
		return false;
	}

	if(Context.GoalIdx >= 0)
		return true;

	if(Context.Algorithm == 2)
	{
		PfRheaWorker(Context);
		return Context.GoalIdx >= 0 && !PfSearchCancelled(Context);
	}
	if(Context.Algorithm == 3)
	{
		PfBmctsWorker(Context);
		return Context.GoalIdx >= 0 && !PfSearchCancelled(Context);
	}

	// v6.15: event-chunked A*/Beam with an automatic halving ladder. A coarse
	// chunk that cannot reach a finish is retried at half the chunk size down
	// to 1 (= the exact per-tick search), so chunking can never make a
	// findable path unfindable — it only fails slower.
	PfAStarSearchState &Search = *Context.pSearch;
	bool FirstRun = true;
	while(!PfSearchCancelled(Context))
	{
		if(!FirstRun)
		{
			if(!PfAStarInit(Context))
			{
				dbg_msg("pathfinder", "A* init failed (no world snapshot, character or finish tiles)");
				break;
			}
		}
		FirstRun = false;
		// Near-finish stall watch: track the best H across steps. If it sits
		// inside the terminal zone and has not moved for PF_A_STALL_SECONDS,
		// park the open set and restart from the lowest-H node as a greedy
		// walk (own visited map, no rollbacks). One attempt per search run;
		// the ladder re-init resets the latch.
		float StallBestH = 1e18f;
		auto NowMs = []() {
			return std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch())
				.count();
		};
		int64_t StallLastMs = NowMs();
		int result = 0;
		while(!PfSearchCancelled(Context))
		{
			if(!Search.m_Greedy && !Search.m_GreedyTried)
			{
				const float BestH = Context.pBestH->load(std::memory_order_relaxed);
				if(BestH < StallBestH - 0.01f)
				{
					StallBestH = BestH;
					StallLastMs = NowMs();
				}
				else if(BestH <= PF_A_STALL_H_TICKS &&
					NowMs() - StallLastMs >= (int64_t)(PF_A_STALL_SECONDS * 1000.0f))
				{
					// Pick the open node closest to a finish (same scan the
					// live preview uses).
					int BestIdx = -1;
					float BestEntH = 1e18f;
					KxPfOpenEnt BestEnt{};
					for(const KxPfOpenEnt &ent : Search.m_Open)
					{
						if(ent.Idx >= 0 && ent.Idx < PfNodeTotal(Search) && ent.H < BestEntH)
						{
							BestEntH = ent.H;
							BestEnt = ent;
							BestIdx = ent.Idx;
						}
					}
					if(BestIdx >= 0)
					{
						AStarNode Branch = PfNodeGet(Search, BestIdx);
						Search.m_OpenBackup = std::move(Search.m_Open);
						Search.m_Open.clear();
						Search.m_GreedyG.Clear();
						Search.m_GreedyG.Reserve(1 << 14);
						Search.m_GreedyG.Set(PfAStarKey(Branch.Core, Branch.FreezeTime, Branch.Grounded), Branch.G);
						PfAStarHeapPush(Search.m_Open, {BestIdx, BestEnt.H, BestEnt.H});
						Search.m_Greedy = true;
						Search.m_GreedyTried = true;
						dbg_msg("pathfinder", "near-finish stall: greedy walk from node %d (h=%.1f, open parked %zu)",
							BestIdx, BestEnt.H, Search.m_OpenBackup.size());
					}
				}
			}
			result = PfAStarStep(Context);

			// The greedy walk exhausted its branch (open empty): restore the
			// parked open set and resume the normal search. No re-init — the
			// stall fallback must not roll the search back to the root.
			if(result < 0 && Search.m_Greedy && Search.m_Open.empty())
			{
				Search.m_Open = std::move(Search.m_OpenBackup);
				Search.m_OpenBackup.clear();
				Search.m_Greedy = false;
				dbg_msg("pathfinder", "greedy walk failed (no finish reachable from the best branch) — resuming search");
				result = 0;
			}

			// v6.15: compress old nodes once the active tail fills up.
			if(Search.m_Nodes.size() >= PF_NODE_SEG_SIZE)
				PfCompactNodeSegment(Search, *Context.pDataMutex);

			// Live preview: often early (so the first chunk shows up fast),
			// then throttled — the full path copy under the mutex is not free.
			if(*Context.pExpandCount <= 8 || *Context.pExpandCount % 64 == 0)
			{
				if(Context.pPreviewPath)
					PfAStarUpdatePreviewFor(Context);
				else if(Context.LegacyPreview)
					PfAStarUpdatePreview();
			}

			if(result != 0)
				break;
		}
		if(PfSearchCancelled(Context))
			return false;
		if(result == 1)
		{
			dbg_msg("pathfinder", "A* goal reached: %d expansions, %d nodes (chunk %d)",
				*Context.pExpandCount, PfNodeTotal(Search), Context.ChunkSize);
			if(Context.ChunkSize > 1 && Context.PolishPasses > 0)
				PfRefineFoundPath(Context, Refined);
			return !PfSearchCancelled(Context);
		}
		if(Context.ChunkSize > 1)
		{
			dbg_msg("pathfinder", "chunk %d found no path — retrying with chunk %d",
				Context.ChunkSize, Context.ChunkSize / 2);
			Context.ChunkSize /= 2;
			continue;
		}
		break;
	}

	return false;
}

void CBotNet::PfThreadWorker(PfAStarRunContext Context)
{
	PfChunkResult Refined;
	const bool Ordinary = !Context.ExactGoal;
	const bool Found = Ordinary ? PfRunOrdinarySearch(Context, Refined) : PfRunSearch(Context, Refined);
	m_PfAGoalIdx = Context.GoalIdx;
	m_PfSimStartTick = Context.SimStartTick;
	m_PfAChunkCur = Context.ChunkSize;
	m_PfARefined = Ordinary ? !Refined.traj.empty() && Refined.traj.size() == Refined.inputs.size() + 1 :
				  Found && !Refined.inputs.empty();
	if(m_PfARefined)
	{
		m_PfARefinedInputs = std::move(Refined.inputs);
		m_PfARefinedPath = std::move(Refined.traj);
		m_PfARefinedSegs = std::move(Refined.hookSegs);
		m_PfARefinedEnd = Context.RootCore;
		PfSeqApplyEnd(m_PfARefinedEnd, Refined);
		m_PfARefinedEndFreeze = Refined.endFreezeTime;
	}
	else
	{
		m_PfARefinedInputs.clear();
		m_PfARefinedPath.clear();
		m_PfARefinedSegs.clear();
	}
	m_PfThreadResult.store(Found ? 1 : -1);
	m_PfThreadRunning.store(false);
}

bool CBotNet::PfEvalSequence(const PfAState &cur, int curFreeze, int tickOffset,
	const std::vector<CNetObj_PlayerInput> &inSeq, PfChunkResult &out, bool FastSim)
{
	int LocalID = m_PfLocalID;
	CCharacter *pBot = PfSimWorldBot(m_PfSimWorld, m_PfBaseWorld, LocalID);
	if(!pBot)
		return false;
	pBot = PfSpawnSimBot(m_PfSimWorld, LocalID, cur.Pos, cur.Vel,
		cur.HookState, cur.HookPos, cur.HookDir, cur.HookTick, curFreeze, cur.Jumped);
	if(!pBot)
		return false;
	CCharacterCore c = pBot->GetCore();
	c.m_JumpedTotal = cur.JumpedTotal;
	pBot->SetCore(c);
	CCharacterCore savedCore = pBot->GetCore();
	vec2 savedPos = pBot->m_Pos;
	int savedFreeze = pBot->m_FreezeTime;
	PfSimulateChunk(m_PfSimWorld, LocalID, pBot, inSeq, m_PfSimStartTick + tickOffset, out,
		m_pForbiddenGrid, PfCustomFinishSimGrid(), FastSim, m_PfUseExactGoal, m_PfExactGoal);
	if((pBot = m_PfSimWorld->GetCharacterById(LocalID)))
	{
		pBot->SetCore(savedCore);
		pBot->m_Pos = savedPos;
		pBot->m_FreezeTime = savedFreeze;
	}
	return true;
}


bool CBotNet::PfEvalSequence(PfAStarRunContext &Context, const PfAState &cur, int curFreeze, int tickOffset,
	const std::vector<CNetObj_PlayerInput> &inSeq, PfChunkResult &out, bool FastSim)
{
	int LocalID = Context.LocalID;
	CCharacter *pBot = PfSimWorldBot(Context.pSimWorld, Context.pBaseWorld, LocalID);
	if(!pBot)
		return false;
	pBot = PfSpawnSimBot(Context.pSimWorld, LocalID, cur.Pos, cur.Vel,
		cur.HookState, cur.HookPos, cur.HookDir, cur.HookTick, curFreeze, cur.Jumped);
	if(!pBot)
		return false;
	CCharacterCore c = pBot->GetCore();
	c.m_JumpedTotal = cur.JumpedTotal;
	pBot->SetCore(c);
	CCharacterCore savedCore = pBot->GetCore();
	vec2 savedPos = pBot->m_Pos;
	int savedFreeze = pBot->m_FreezeTime;
	PfSimulateChunk(Context.pSimWorld, LocalID, pBot, inSeq, Context.SimStartTick + tickOffset, out,
		Context.pForbiddenGrid, Context.pCustomFinishGrid, FastSim, Context.ExactGoal, Context.ExactGoalPos,
		Context.TargetValid, Context.TargetPoint, Context.GoalRadius, Context.WholeFinishTile);
	if((pBot = Context.pSimWorld->GetCharacterById(LocalID)))
	{
		pBot->SetCore(savedCore);
		pBot->m_Pos = savedPos;
		pBot->m_FreezeTime = savedFreeze;
	}
	return true;
}

float CBotNet::PfSeqScore(const std::vector<vec2> &vFinishes, const PfChunkResult &res, bool freezeSupport)
{
	if(res.died && !res.reachedFinish)
		return -1e18f;
	if(res.forbiddenTicks > 0)
		return -1e18f;
	if(!freezeSupport && res.freezeTicks > 0)
		return -1e18f;
	if(res.reachedFinish)
		return 1e9f - (float)res.traj.size();
	return -PfAStarHeuristic(res.endPos, PfGoalPos(vFinishes,res.endPos));
}

float CBotNet::PfSeqScore(const PfAStarRunContext &Context, const PfChunkResult &res)
{
	if(res.died && !res.reachedFinish) return -1e18f;
	if(res.forbiddenTicks > 0) return -1e18f;
	if(!Context.FreezeSupport && res.freezeTicks > 0) return -1e18f;
	if(res.reachedFinish) return 1e9f - (float)res.traj.size();
	return -PfAStarContextHeuristic(Context, res.endPos);
}

void CBotNet::PfSeqApplyEnd(PfAState &st, const PfChunkResult &res)
{
	st.Pos = res.endPos;
	st.Vel = res.endVel;
	st.HookState = res.endHookState;
	st.HookPos = res.endHookPos;
	st.HookDir = res.endHookDir;
	st.HookTick = res.endHookTick;
	st.Jumped = res.endJumped;
	st.JumpedTotal = res.endJumpedTotal;
}

void CBotNet::PfSeqAppend(std::vector<vec2> &fullTraj, std::vector<PfHookSeg> &fullSegs,
	std::vector<CNetObj_PlayerInput> &fullInputs, const PfChunkResult &res, const std::vector<CNetObj_PlayerInput> &inSeq)
{
	int used = (int)res.traj.size() - 1;
	for(int t = 0; t < used && t < (int)inSeq.size(); t++)
		fullInputs.push_back(inSeq[t]);
	for(size_t k = 1; k < res.traj.size(); k++)
		fullTraj.push_back(res.traj[k]);
	for(const PfHookSeg &s : res.hookSegs)
		fullSegs.push_back(s);
}

void CBotNet::PfSeqFinalize(PfAState cur, int curFreeze, int tickOffset, std::vector<vec2> &fullTraj,
	std::vector<PfHookSeg> &fullSegs, std::vector<CNetObj_PlayerInput> &fullInputs)
{
	std::lock_guard<std::mutex> lock(m_PfDataMutex);
	AStarNode node;
	node.Core = cur;
	node.FreezeTime = curFreeze;
	node.Grounded = false;
	node.G = (float)tickOffset;
	node.H = 0.0f;
	node.F = node.G;
	node.ParentIdx = 0;
	node.PrimIdx = 0;
	node.PrimTicks = 0;
	node.TickOffset = tickOffset;
	node.FreezeChainTicks = 0;
	node.ForbiddenChainTicks = 0;
	node.Traj = std::move(fullTraj);
	node.Inputs = std::move(fullInputs);
	node.HookSegs = std::move(fullSegs);
	m_PfAGoalIdx = PfNodeAppend(std::move(node));
}

void CBotNet::PfSeqFinalize(PfAStarRunContext &Context, PfAState cur, int curFreeze, int tickOffset,
	std::vector<vec2> &fullTraj, std::vector<PfHookSeg> &fullSegs,
	std::vector<CNetObj_PlayerInput> &fullInputs)
{
	AStarNode node;
	node.Core = cur;
	node.FreezeTime = curFreeze;
	node.Grounded = false;
	node.G = (float)tickOffset;
	node.H = 0.0f;
	node.F = node.G;
	node.ParentIdx = 0;
	node.PrimIdx = 0;
	node.PrimTicks = 0;
	node.TickOffset = tickOffset;
	node.Traj = std::move(fullTraj);
	node.Inputs = std::move(fullInputs);
	node.HookSegs = std::move(fullSegs);
	std::lock_guard<std::mutex> Lock(*Context.pDataMutex);
	Context.GoalIdx = PfNodeAppend(*Context.pSearch, std::move(node));
}

void CBotNet::PfRheaWorker(PfAStarRunContext &Context)
{
	int LocalID = Context.LocalID;
	static const int s_aPopulation[] = {12, 12, 24, 48, 96, 128};
	static const int s_aGenerations[] = {5, 5, 10, 10, 10, 15};
	const int Effort = pf_clamp(Context.Effort, 0, 6);
	int Pop = Effort == 6 ? Context.RheaPopulation : s_aPopulation[Effort];
	int Gens = Effort == 6 ? Context.RheaGenerations : s_aGenerations[Effort];
	float W = PfAStarContextWeight(Context) / 100.0f;
	if(W < 1.0f)
		W = 1.0f;
	if(W > 20.0f)
		W = 20.0f;
	CCollision *pColl = Context.pSimWorld->Collision();
	float hookLength = 380.0f;
	if(CCharacter *pBaseChar = Context.pBaseWorld->GetCharacterById(LocalID))
	{
		float hl = pBaseChar->GetCore().m_Tuning.m_HookLength;
		if(hl > 1.0f && hl < 10000.0f)
			hookLength = hl;
	}
	bool freezeSupport = Context.FreezeSupport != 0;
	int64_t simBudget = pf_clamp(Context.NodeBudget, 1000, 100000000);

	uint64_t rngState = 0x9E3779B97F4A7C15ull ^ (uint64_t)(uint32_t)Context.SimStartTick;
	auto rnd = [&]() -> uint64_t {
		rngState ^= rngState << 13;
		rngState ^= rngState >> 7;
		rngState ^= rngState << 17;
		return rngState;
	};
	auto rndInt = [&](int n) -> int { return (int)(rnd() % (uint64_t)(n > 0 ? n : 1)); };

	std::vector<int> pop;
	pop.push_back(0);

	int64_t sims = 0;
	int gens = 0;
	bool done = false;
	const bool FastSim = Context.FastSim != 0;
	std::vector<CNetObj_PlayerInput> one(1);
	PfChunkResult res;
	while(!done && !PfSearchCancelled(Context) &&
		PfNodeTotal(*Context.pSearch) < simBudget)
	{
		for(int g = 0; g < Gens && !done && !PfSearchCancelled(Context); g++)
		{
			if(pop.empty())
				break;
			int parentIdx = pop[0];
			if(pop.size() > 1)
			{
				int a = pop[rndInt((int)pop.size())];
				int b = pop[rndInt((int)pop.size())];
				parentIdx = (PfNodeGet(*Context.pSearch, a).F <= PfNodeGet(*Context.pSearch, b).F) ? a : b;
			}
			AStarNode parent = PfNodeGet(*Context.pSearch, parentIdx);
			for(size_t pi = 0; pi < pop.size(); pi++)
			{
				if(pop[pi] == parentIdx)
				{
					pop.erase(pop.begin() + pi);
					break;
				}
			}
			gens++;
			if(parent.FreezeTime > 0)
			{
				int ft = parent.FreezeTime;
				std::vector<CNetObj_PlayerInput> ff(ft);
				for(int t = 0; t < ft; t++)
				{
					mem_zero(&ff[t], sizeof(ff[t]));
					ff[t].m_TargetY = -1;
				}
				PfChunkResult resFF;
				sims++;
				if(!PfEvalSequence(Context, parent.Core, parent.FreezeTime, parent.TickOffset, ff, resFF, false)
					|| (resFF.died && !resFF.reachedFinish) || resFF.forbiddenTicks > 0)
					continue;
				ft = resFF.ticksSimulated;
				if(ft <= 0)
					continue;
				ff.resize(ft);
				AStarNode child;
				child.Core = parent.Core;
				PfSeqApplyEnd(child.Core, resFF);
				child.FreezeTime = resFF.endFreezeTime;
				child.Grounded = pColl->IsOnGround(child.Core.Pos, CCharacterCore::PhysicalSize());
				child.G = parent.G + (float)ft;
				child.H = PfAStarContextHeuristic(Context, child.Core.Pos);
				child.F = child.G + W * child.H;
				child.ParentIdx = parentIdx;
				child.PrimIdx = 0;
				child.PrimTicks = ft;
				child.TickOffset = parent.TickOffset + ft;
				child.FreezeChainTicks = parent.FreezeChainTicks + ft;
				child.ForbiddenChainTicks = parent.ForbiddenChainTicks + resFF.forbiddenTicks;
				child.Traj = std::move(resFF.traj);
				child.Inputs = std::move(ff);
				child.HookSegs = std::move(resFF.hookSegs);
				const bool ChildFinish = resFF.reachedFinish || PfAStarContextAtGoal(Context, resFF.endPos);
				const int ChildFreezeChain = child.FreezeChainTicks;
				const int ChildForbiddenChain = child.ForbiddenChainTicks;
				int childIdx;
				{
					std::lock_guard<std::mutex> lock(*Context.pDataMutex);
					childIdx = PfNodeAppend(*Context.pSearch, std::move(child));
				}
				if(ChildFinish && (freezeSupport || ChildFreezeChain == 0) && ChildForbiddenChain == 0)
				{
					Context.GoalIdx = childIdx;
					done = true;
					break;
				}
				pop.push_back(childIdx);
				continue;
			}
			CNetObj_PlayerInput aC[128];
			int aCodes[128];
			const PfHookTargets *pTargets = (parent.Core.HookState == HOOK_IDLE)
				? PfAStarHookTargetsFor(*Context.pSearch, parent.Core, pColl, hookLength)
				: nullptr;
			int nC = PfBuildTickCandidates(parent.Core, pColl, hookLength, pTargets, aC, aCodes);
			for(int ci = 0; ci < nC && !done; ci++)
			{
				one[0] = aC[ci];
				sims++;
				if(!PfEvalSequence(Context, parent.Core, parent.FreezeTime, parent.TickOffset, one, res, FastSim))
					continue;
				if(res.died && !res.reachedFinish)
					continue;
				if(res.forbiddenTicks > 0)
					continue;
				if(!freezeSupport && res.freezeTicks > 0)
					continue;
				PfAState endCore = parent.Core;
				PfSeqApplyEnd(endCore, res);
				bool endGrounded = pColl->IsOnGround(endCore.Pos, CCharacterCore::PhysicalSize());
				float newG = parent.G + 1.0f;
				uint64_t key = PfAStarKey(endCore, res.endFreezeTime, endGrounded);
				const float *pOldG = Context.pSearch->m_BestG.Find(key);
				if(pOldG && *pOldG <= newG)
					continue;
				Context.pSearch->m_BestG.Set(key, newG);
				AStarNode child;
				child.Core = endCore;
				child.FreezeTime = res.endFreezeTime;
				child.Grounded = endGrounded;
				child.G = newG;
				child.H = PfAStarContextHeuristic(Context, endCore.Pos);
				child.F = child.G + W * child.H;
				child.ParentIdx = parentIdx;
				child.PrimIdx = aCodes[ci];
				child.AimX = aC[ci].m_TargetX;
				child.AimY = aC[ci].m_TargetY;
				child.PrimTicks = 1;
				child.TickOffset = parent.TickOffset + 1;
				child.FreezeChainTicks = parent.FreezeChainTicks + res.freezeTicks;
				child.ForbiddenChainTicks = parent.ForbiddenChainTicks + res.forbiddenTicks;
				if(child.H < Context.pBestH->load(std::memory_order_relaxed))
					Context.pBestH->store(child.H, std::memory_order_relaxed);
				const bool ChildFinish = res.reachedFinish || PfAStarContextAtGoal(Context, res.endPos);
				const int ChildFreezeChain = child.FreezeChainTicks;
				const int ChildForbiddenChain = child.ForbiddenChainTicks;
				int childIdx;
				{
					std::lock_guard<std::mutex> lock(*Context.pDataMutex);
					childIdx = PfNodeAppend(*Context.pSearch, std::move(child));
				}
				if(ChildFinish && (freezeSupport || ChildFreezeChain == 0) && ChildForbiddenChain == 0)
				{
					Context.GoalIdx = childIdx;
					done = true;
					break;
				}
				pop.push_back(childIdx);
			}
		}
		*Context.pExpandCount = gens;
		if(Context.pSearch->m_Nodes.size() >= PF_NODE_SEG_SIZE)
			PfCompactNodeSegment(*Context.pSearch, *Context.pDataMutex);
		if(!done)
		{
			std::sort(pop.begin(), pop.end(), [&](int a, int b) { return PfNodeGet(*Context.pSearch, a).F < PfNodeGet(*Context.pSearch, b).F; });
			if((int)pop.size() > Pop)
				pop.resize(Pop);
			if(pop.empty())
				break;
		}
		if(!done && !pop.empty() && (gens % 64 == 0 || (Context.LivePrefix && gens <= 8)))
		{
			if(Context.pPreviewPath)
			{
				if(Context.LivePrefix && Context.pOwner)
				{
					std::vector<CNetObj_PlayerInput> vInputs;
					PfBuildNodeInputs(*Context.pSearch, pop[0], vInputs);
					Context.pOwner->RtPfPublishLivePrefix(Context, std::move(vInputs));
				}
				std::vector<vec2> vPath;
				std::vector<PfHookSeg> vSegs;
				PfBuildNodePath(*Context.pSearch, pop[0], vPath, vSegs);
				if(!vPath.empty())
				{
					if(Context.pPreviewMutex)
					{
						std::lock_guard<std::mutex> Lock(*Context.pPreviewMutex);
						*Context.pPreviewPath = std::move(vPath);
					}
					else
						*Context.pPreviewPath = std::move(vPath);
				}
			}
			else if(Context.LegacyPreview)
				PfAStarResimulatePath(pop[0]);
		}
		if(!done && gens % 4096 == 0 && gens > 0)
			dbg_msg("pathfinder", "RHEA progress: %d generations, %lld sims, %d nodes", gens, (long long)sims, PfNodeTotal(*Context.pSearch));
	}
	if(done)
	{
		const AStarNode Goal = PfNodeGet(*Context.pSearch, Context.GoalIdx);
		dbg_msg("pathfinder", "RHEA done: %d ticks (%lld sims, %d nodes)", Goal.TickOffset, (long long)sims, PfNodeTotal(*Context.pSearch));
		return;
	}
	dbg_msg("pathfinder", "RHEA stopped: %lld sims, %d nodes", (long long)sims, PfNodeTotal(*Context.pSearch));
}

void CBotNet::PfBmctsWorker(PfAStarRunContext &Context)
{
	if(!Context.pSearch || !Context.pBaseWorld || !Context.pSimWorld || !Context.pGoalTiles ||
		!Context.pDataMutex || !Context.pCancel || !Context.pExpandCount)
	{
		if(Context.LegacyPreview)
		{
			m_PfThreadResult.store(-1);
			m_PfThreadRunning.store(false);
		}
		return;
	}
	if(Context.GoalIdx == 0)
	{
		if(!Context.LegacyPreview)
		{
			std::vector<vec2> Traj{Context.RootCore.Pos, Context.RootCore.Pos};
			std::vector<PfHookSeg> Segs;
			std::vector<CNetObj_PlayerInput> Inputs(1);
			mem_zero(&Inputs[0], sizeof(Inputs[0]));
			Inputs[0].m_TargetY = -1;
			PfSeqFinalize(Context, Context.RootCore, Context.RootFreeze, 1, Traj, Segs, Inputs);
		}
		else
		{
			m_PfThreadResult.store(1);
			m_PfThreadRunning.store(false);
		}
		return;
	}
	const std::vector<vec2> &vFinishes = *Context.pGoalTiles;
	int LocalID = Context.LocalID;
	int Iters = Context.MctsIters;
	int HookAngles = Context.HookAngles;
	CCollision *pColl = Context.pSimWorld->Collision();
	float hookLength = 380.0f;
	if(CCharacter *pBaseChar = Context.pBaseWorld->GetCharacterById(LocalID))
	{
		float hl = pBaseChar->GetCore().m_Tuning.m_HookLength;
		if(hl > 1.0f && hl < 10000.0f)
			hookLength = hl;
	}
	bool freezeSupport = Context.FreezeSupport != 0;
	int64_t simBudget = pf_clamp(Context.NodeBudget, 1000, 100000000);

	uint64_t rngState = 0xC0FFEE123456789ull ^ (uint64_t)(uint32_t)Context.SimStartTick;
	auto rnd = [&]() -> uint64_t {
		rngState ^= rngState << 13;
		rngState ^= rngState >> 7;
		rngState ^= rngState << 17;
		return rngState;
	};
	auto rndInt = [&](int n) -> int { return (int)(rnd() % (uint64_t)(n > 0 ? n : 1)); };

	struct BNode
	{
		int parent;
		int depth;
		std::vector<CNetObj_PlayerInput> in;
		PfAState st;
		int freeze;
		int nCand;
		int chainFreeze;
		int chainForbidden;
		double sum;
		int visits;
		std::vector<int> children;
	};
	std::vector<BNode> nodes;
	BNode rootNode;
	rootNode.parent = -1;
	rootNode.depth = 0;
	{
		const AStarNode Root = PfNodeGet(*Context.pSearch, 0);
		rootNode.st = Root.Core;
		rootNode.freeze = Root.FreezeTime;
	}
	rootNode.nCand = -1;
	rootNode.chainFreeze = 0;
	rootNode.chainForbidden = 0;
	rootNode.sum = 0.0;
	rootNode.visits = 0;
	nodes.push_back(rootNode);

	int64_t sims = 0;
	int iters = 0;
	bool done = false;
	std::vector<CNetObj_PlayerInput> winPath;
	int bestLeaf = -1;
	double bestLeafScore = -1e300;
	auto buildPreview = [&](int leafIdx) {
		if(!Context.LegacyPreview && !Context.pPreviewPath) return;
		std::vector<int> chain;
		for(int b = leafIdx; b >= 0; b = nodes[b].parent)
			chain.push_back(b);
		std::reverse(chain.begin(), chain.end());
		if(Context.LivePrefix && Context.pOwner)
		{
			std::vector<CNetObj_PlayerInput> vInputs;
			for(size_t i = 1; i < chain.size(); ++i)
			{
				const auto &Inputs = nodes[chain[i]].in;
				vInputs.insert(vInputs.end(), Inputs.begin(), Inputs.end());
			}
			Context.pOwner->RtPfPublishLivePrefix(Context, std::move(vInputs));
		}
		std::vector<vec2> path;
		std::vector<PfHookSeg> segs;
		path.push_back(nodes[0].st.Pos);
		for(size_t i = 1; i < chain.size(); i++)
		{
			const BNode &c = nodes[chain[i]];
			const BNode &p = nodes[chain[i - 1]];
			path.push_back(c.st.Pos);
			if(c.st.HookState == HOOK_GRABBED && p.st.HookState != HOOK_GRABBED)
				segs.push_back({c.st.Pos, c.st.HookPos});
		}
		if(Context.pPreviewPath)
		{
			if(Context.pPreviewMutex)
			{
				std::lock_guard<std::mutex> lock(*Context.pPreviewMutex);
				*Context.pPreviewPath = std::move(path);
			}
			else
				*Context.pPreviewPath = std::move(path);
			return;
		}
		std::lock_guard<std::mutex> lock(*Context.pDataMutex);
		m_PfVPath = std::move(path);
		m_PfVHookSegs = std::move(segs);
	};

	while(!done &&
		!(Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) &&
		!(Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed)) &&
		(int)nodes.size() < simBudget)
	{
		for(int it = 0; it < Iters && !done &&
			!(Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) &&
			!(Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed)); it++)
		{
			if((Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) ||
				(Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed)) ||
				(int)nodes.size() >= simBudget)
				break;
			int node = 0;
			while(true)
			{
				int curFreeze = nodes[node].freeze;
				int curDepth = nodes[node].depth;
				PfAState curSt = nodes[node].st;
				if(curFreeze > 0)
				{
					if(!nodes[node].children.empty())
					{
						node = nodes[node].children[0];
						continue;
					}
					const int EdgeTicks = curFreeze;
					std::vector<CNetObj_PlayerInput> edge(EdgeTicks);
					for(int t = 0; t < EdgeTicks; t++)
					{
						mem_zero(&edge[t], sizeof(edge[t]));
						edge[t].m_TargetY = -1;
					}
					PfChunkResult r1;
					sims++;
					if(!PfEvalSequence(Context, curSt, curFreeze, curDepth, edge, r1, false))
						break;
					BNode ch;
					ch.parent = node;
					ch.depth = curDepth + (int)edge.size();
					ch.in = std::move(edge);
					ch.st = curSt;
					PfSeqApplyEnd(ch.st, r1);
					ch.freeze = r1.endFreezeTime;
					ch.nCand = -1;
					ch.chainFreeze = nodes[node].chainFreeze + curFreeze;
					ch.chainForbidden = nodes[node].chainForbidden + r1.forbiddenTicks;
					ch.sum = 0.0;
					ch.visits = 0;
					nodes.push_back(std::move(ch));
					int childIdx = (int)nodes.size() - 1;
					nodes[node].children.push_back(childIdx);
					if((r1.reachedFinish || PfAStarContextAtGoal(Context, r1.endPos)) &&
						(freezeSupport || nodes[childIdx].chainFreeze == 0) && nodes[childIdx].chainForbidden == 0)
					{
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += 1e6;
							nodes[b].visits++;
						}
						winPath.clear();
						for(int b = childIdx; b > 0; b = nodes[b].parent)
							winPath.insert(winPath.begin(), nodes[b].in.begin(), nodes[b].in.end());
						done = true;
					}
					else if((r1.died && !r1.reachedFinish) || r1.forbiddenTicks > 0 || nodes[childIdx].chainForbidden > 0 || (!freezeSupport && nodes[childIdx].chainFreeze > 0))
					{
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += -1e5;
							nodes[b].visits++;
						}
					}
					else
					{
						double sc = (double)PfSeqScore(Context, r1);
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += sc;
							nodes[b].visits++;
						}
						if(sc > bestLeafScore)
						{
							bestLeafScore = sc;
							bestLeaf = childIdx;
						}
					}
					break;
				}
				int nCand = nodes[node].nCand;
				if(nCand < 0)
				{
					CNetObj_PlayerInput aTmp[128];
					const PfHookTargets *pTargets = (curSt.HookState == HOOK_IDLE)
						? PfAStarHookTargetsFor(*Context.pSearch, curSt, pColl, hookLength)
						: nullptr;
					nCand = PfBuildTickCandidates(curSt, pColl, hookLength, pTargets, aTmp, nullptr);
					nodes[node].nCand = nCand;
				}
				if(nCand == 0)
				{
					for(int b = node; b >= 0; b = nodes[b].parent)
					{
						nodes[b].sum += -1e5;
						nodes[b].visits++;
					}
					break;
				}
				if((int)nodes[node].children.size() < nCand)
				{
					CNetObj_PlayerInput aC[128];
					const PfHookTargets *pTargets = (curSt.HookState == HOOK_IDLE)
						? PfAStarHookTargetsFor(*Context.pSearch, curSt, pColl, hookLength)
						: nullptr;
					PfBuildTickCandidates(curSt, pColl, hookLength, pTargets, aC, nullptr);
					int tried = (int)nodes[node].children.size();
					int pick = tried + rndInt(nCand - tried);
					std::swap(aC[tried], aC[pick]);
					std::vector<CNetObj_PlayerInput> edge(1, aC[tried]);
					PfChunkResult r1;
					sims++;
					if(!PfEvalSequence(Context, curSt, curFreeze, curDepth, edge, r1, Context.FastSim != 0))
						break;
					BNode ch;
					ch.parent = node;
					ch.depth = curDepth + 1;
					ch.in = std::move(edge);
					ch.st = curSt;
					PfSeqApplyEnd(ch.st, r1);
					ch.freeze = r1.endFreezeTime;
					ch.nCand = -1;
					ch.chainFreeze = nodes[node].chainFreeze + r1.freezeTicks;
					ch.chainForbidden = nodes[node].chainForbidden + r1.forbiddenTicks;
					ch.sum = 0.0;
					ch.visits = 0;
					nodes.push_back(std::move(ch));
					int childIdx = (int)nodes.size() - 1;
					nodes[node].children.push_back(childIdx);
					if((r1.reachedFinish || PfAStarContextAtGoal(Context, r1.endPos)) &&
						(freezeSupport || nodes[childIdx].chainFreeze == 0) && nodes[childIdx].chainForbidden == 0)
					{
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += 1e6;
							nodes[b].visits++;
						}
						winPath.clear();
						for(int b = childIdx; b > 0; b = nodes[b].parent)
							winPath.insert(winPath.begin(), nodes[b].in.begin(), nodes[b].in.end());
						done = true;
					}
					else if((r1.died && !r1.reachedFinish) || r1.forbiddenTicks > 0 || nodes[childIdx].chainForbidden > 0 || (!freezeSupport && nodes[childIdx].chainFreeze > 0))
					{
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += -1e5;
							nodes[b].visits++;
						}
					}
					else
					{
						double sc = (double)PfSeqScore(Context, r1);
						for(int b = childIdx; b >= 0; b = nodes[b].parent)
						{
							nodes[b].sum += sc;
							nodes[b].visits++;
						}
						if(sc > bestLeafScore)
						{
							bestLeafScore = sc;
							bestLeaf = childIdx;
						}
					}
					break;
				}
				float logN = logf((float)nodes[node].visits + 1.0f);
				double bestU = -1e300;
				int bestChild = -1;
				for(int cIdx : nodes[node].children)
				{
					const BNode &c = nodes[cIdx];
					double exploit = (c.visits > 0) ? c.sum / (double)c.visits : 1e18;
					double explore = 1.4 * sqrtf(logN / (float)(c.visits > 0 ? c.visits : 1));
					double u = exploit + explore;
					if(u > bestU)
					{
						bestU = u;
						bestChild = cIdx;
					}
				}
				if(bestChild < 0)
					break;
				node = bestChild;
			}
			iters++;
		}
		*Context.pExpandCount = iters;
		if(!done && bestLeaf >= 0)
			buildPreview(bestLeaf);
	}
	if(!winPath.empty())
	{
		const AStarNode Root = PfNodeGet(*Context.pSearch, 0);
		PfChunkResult res;
		if(PfEvalSequence(Context, Root.Core, Root.FreezeTime, 0, winPath, res, false) &&
			(res.reachedFinish || PfAStarContextAtGoal(Context, res.endPos)))
		{
			std::vector<vec2> fullTraj;
			fullTraj.push_back(Root.Core.Pos);
			std::vector<PfHookSeg> fullSegs;
			std::vector<CNetObj_PlayerInput> fullInputs;
			PfSeqAppend(fullTraj, fullSegs, fullInputs, res, winPath);
			int totalTicks = (int)res.traj.size() - 1;
			PfAState endSt = Root.Core;
			PfSeqApplyEnd(endSt, res);
			PfSeqFinalize(Context, endSt, res.endFreezeTime, totalTicks, fullTraj, fullSegs, fullInputs);
			dbg_msg("pathfinder", "BMCTS done: %d ticks (%lld sims)", totalTicks, (long long)sims);
			if(Context.LegacyPreview) m_PfThreadResult.store(1);
			if(Context.LegacyPreview) m_PfThreadRunning.store(false);
			return;
		}
	}
	if(bestLeaf >= 0)
		buildPreview(bestLeaf);
	dbg_msg("pathfinder", "BMCTS stopped: %lld sims, %d tree nodes", (long long)sims, (int)nodes.size());
	if(Context.LegacyPreview) m_PfThreadResult.store(-1);
	if(Context.LegacyPreview) m_PfThreadRunning.store(false);
}

void CBotNet::PfThreadStart()
{
	PfThreadStop();
	m_PfThreadResult.store(0);
	m_PfThreadCancel.store(false);
	m_PfThreadRunning.store(true);
	PfAStarRunContext Context = PfMakeAStarRunContext();
	m_PfRunFreezeSupport = Context.FreezeSupport != 0;
	m_PfThread = std::thread(&CBotNet::PfThreadWorker, this, Context);
}

void CBotNet::PfThreadStop()
{
	if(!m_PfThread.joinable())
		return;
	m_PfThreadCancel.store(true);
	m_PfThread.join();
	m_PfThreadRunning.store(false);
	m_PfThreadCancel.store(false);
}
