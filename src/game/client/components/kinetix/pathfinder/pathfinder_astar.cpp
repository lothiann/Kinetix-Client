#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>
#include <engine/external/lz4/lz4.h>
#include <algorithm>
#include <chrono>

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
// lock (nodes are immutable and the renderer reads them under m_PfDataMutex);
// publishing the segment takes m_PfSearch.m_SegMutex, freeing the tail m_PfDataMutex.
void CBotNet::PfCompactNodeSegment(PfAStarSearchState &Search)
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
		std::lock_guard<std::mutex> DataLock(m_PfDataMutex);
		Search.m_Nodes.clear();
	}
	dbg_msg("pathfinder", "node compaction: %d nodes, %.1f MB -> %.1f MB (%d segments)",
		Count, RawMB, CompMB, (int)Search.m_Segs.size());
}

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

int PfEffortBeamWidth()
{
	if(g_Config.m_KxPfEffort == 6)
	{
		int v = g_Config.m_KxPfBeamWidth;
		return v < 8 ? 8 : (v > 4096 ? 4096 : v);
	}
	static const int s_aBeamWidths[] = {2048, 2048, 4096, 4096, 4096, 4096};
	return s_aBeamWidths[PfEffortIndex()];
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

int PfEffortRheaPop()
{
	static const int s_aPops[] = {12, 12, 24, 48, 96, 128};
	return s_aPops[PfEffortIndex()];
}

int PfEffortRheaGens()
{
	if(g_Config.m_KxPfEffort == 6)
	{
		int v = g_Config.m_KxPfRheaGenerations;
		return v < 1 ? 1 : (v > 100 ? 100 : v);
	}
	static const int s_aGens[] = {5, 5, 10, 10, 10, 15};
	return s_aGens[PfEffortIndex()];
}

int PfEffortMctsIters()
{
	static const int s_aIters[] = {300, 300, 600, 1200, 2400, 4800};
	return s_aIters[PfEffortIndex()];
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
	Context.Algorithm = g_Config.m_KxPfAlgorithm;
	Context.Effort = g_Config.m_KxPfEffort;
	Context.BeamWidth = g_Config.m_KxPfBeamWidth;
	Context.Weight = g_Config.m_KxPfAStarWeight;
	Context.NodeBudget = g_Config.m_KxPfAStarNodeBudget;
	Context.RheaPopulation = PfEffortRheaPop();
	Context.RheaGenerations = PfEffortRheaGens();
	Context.MctsIters = PfEffortMctsIters();
	Context.HookAngles = PfEffortHookAngles();
	Context.FreezeSupport = PfEffortFreezeSupport() ? 1 : 0;
	Context.FastSim = g_Config.m_KxPfFastSim;
	Context.ChunkSize = m_PfAChunkCur;
	Context.PolishPasses = g_Config.m_KxPfPolish;
	Context.GoalIdx = m_PfAGoalIdx;
	Context.pExpandCount = &m_PfAExpandCount;
	Context.pBestH = &m_PfABestH;
	Context.pRootH = &m_PfAHRoot;
	Context.pDataMutex = &m_PfDataMutex;
	Context.pCancel = &m_PfThreadCancel;
	Context.LegacyPreview = true;
	Context.SimStartTick = m_PfSimStartTick;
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
	root.F = root.G + (float)W * root.H;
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
		child.F = child.G + (float)W * child.H;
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
			PfAState endCore = cur.Core;
			endCore.Pos = res.endPos;
			endCore.Vel = res.endVel;
			endCore.HookState = res.endHookState;
			endCore.HookPos = res.endHookPos;
			endCore.HookDir = res.endHookDir;
			endCore.HookTick = res.endHookTick;
			endCore.Jumped = res.endJumped;
			endCore.JumpedTotal = res.endJumpedTotal;
			// Chunk edges (more than 1 tick) carry their per-tick trajectory +
			// hook segments so the renderer draws the real arc (old chunk
			// rendering scheme); 1-tick edges stay exact chords.
			const bool ChunkEdge = res.ticksSimulated > 1;
			const std::vector<vec2> &TrajUse = ChunkEdge ? res.traj : emptyTraj;
			const std::vector<PfHookSeg> &SegsUse = ChunkEdge ? res.hookSegs : emptySegs;
			fnPushChild(endCore, res.endFreezeTime, emptyInputs, TrajUse, SegsUse, res.ticksSimulated, res.freezeTicks, res.forbiddenTicks, aCandCodes[ci],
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
	if(Context.pPreviewMutex)
	{
		std::lock_guard<std::mutex> Lock(*Context.pPreviewMutex);
		*Context.pPreviewPath = std::move(vPath);
	}
	else
		*Context.pPreviewPath = std::move(vPath);
}

// RT live planning. The full search takes far longer than a tick, but the
// parent chain of the most promising open node is already a fully simulated,
// validated path from the root. Publish it as a playable prefix (replacing the
// unplayed tail) so the tee starts moving right away; when the search reaches
// the finish, the verified plan replaces whatever of that prefix is unplayed.
void CBotNet::RtPfPublishLivePrefix(PfAStarRunContext &Context)
{
	if(!Context.pSearch || !Context.pOwner)
		return;
	PfAStarSearchState &Search = *Context.pSearch;
	if(Search.m_Open.empty() || PfNodeTotal(Search) == 0)
		return;

	int BestIdx = -1;
	float BestH = 1e18f;
	for(const KxPfOpenEnt &ent : Search.m_Open)
	{
		if(ent.Idx < 0 || ent.Idx >= PfNodeTotal(Search))
			continue;
		if(ent.H < BestH)
		{
			BestH = ent.H;
			BestIdx = ent.Idx;
		}
	}
	if(BestIdx < 0)
		return;

	std::vector<CNetObj_PlayerInput> vIn;
	std::vector<vec2> vPath;
	std::vector<PfHookSeg> vSegs;
	PfBuildNodeInputs(Search, BestIdx, vIn);
	PfBuildNodePath(Search, BestIdx, vPath, vSegs);
	if(vIn.empty() || vPath.size() != vIn.size() + 1)
		return;

	std::lock_guard<std::mutex> Lock(m_RtPfDataMutex);
	if(m_RtPfRebuildPending.load(std::memory_order_relaxed))
		return;
	const int Played = m_RtPfPlayIdx;
	if(Played < 0 || Played > (int)vIn.size() || Played > (int)m_RtPfInputs.size())
		return;
	// Never contradict a tick the tee already played.
	for(int i = 0; i < Played; i++)
	{
		const CNetObj_PlayerInput &A = m_RtPfInputs[i];
		const CNetObj_PlayerInput &B = vIn[i];
		if(A.m_Direction != B.m_Direction || A.m_Jump != B.m_Jump || A.m_Hook != B.m_Hook ||
			A.m_TargetX != B.m_TargetX || A.m_TargetY != B.m_TargetY)
			return;
	}
	// Replace the unplayed tail with this prefix.
	if((int)m_RtPfInputs.size() > Played)
	{
		m_RtPfInputs.resize(Played);
		if((int)m_RtPfPath.size() > Played + 1)
			m_RtPfPath.resize(Played + 1);
		for(int i = (int)m_RtPfHookSegs.size() - 1; i >= 0; i--)
			if(m_RtPfHookSegs[i].tick >= Played)
				m_RtPfHookSegs.erase(m_RtPfHookSegs.begin() + i);
	}
	if((int)m_RtPfPath.size() != Played + 1)
		return;
	const int Left = (int)vIn.size() - Played;
	if(Left <= 0)
		return;
	int Space = m_RtPfBufferLimit > 0 ? m_RtPfBufferLimit : Left;
	if(Space > Left)
		Space = Left;
	if(Space <= 0)
		return;
	const int Base = (int)m_RtPfInputs.size();
	m_RtPfInputs.insert(m_RtPfInputs.end(), vIn.begin() + Played, vIn.begin() + Played + Space);
	m_RtPfPath.insert(m_RtPfPath.end(), vPath.begin() + Played + 1, vPath.begin() + Played + Space + 1);
	int SegPathCursor = Played + 1;
	for(int si = 0; si < (int)vSegs.size(); si++)
	{
		int PathIdx = -1;
		for(int I = SegPathCursor; I <= Played + Space; I++)
		{
			if(vPath[I] == vSegs[si].teePos)
			{
				PathIdx = I;
				break;
			}
		}
		if(PathIdx < 0)
			break;
		m_RtPfHookSegs.push_back({vSegs[si].teePos, vSegs[si].hookPos, Base + (PathIdx - 1 - Played)});
		SegPathCursor = PathIdx + 1;
	}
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
	if(m_PfAGoalIdx < 0 || m_PfAGoalIdx >= PfNodeTotal())
		return;
	const AStarNode GoalNode = PfNodeGet(m_PfAGoalIdx);
	if(!PfEffortFreezeSupport() && GoalNode.FreezeChainTicks > 0)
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

	PfAStarResimulatePath(m_PfAGoalIdx);
	PfBuildNodeInputs(m_PfSearch, m_PfAGoalIdx, m_PfFullInputs);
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
				PfCompactNodeSegment(Search);

			// Live preview: often early (so the first chunk shows up fast),
			// then throttled — the full path copy under the mutex is not free.
			if(*Context.pExpandCount <= 8 || *Context.pExpandCount % 64 == 0)
			{
				if(Context.LivePrefix && Context.pOwner)
					Context.pOwner->RtPfPublishLivePrefix(Context);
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

void CBotNet::PfThreadWorker()
{
	PfAStarRunContext Context = PfMakeAStarRunContext();
	Context.ChunkSize = pf_clamp(g_Config.m_KxPfChunk, 1, 32);
	PfChunkResult Refined;
	const bool Found = PfRunSearch(Context, Refined);
	m_PfAGoalIdx = Context.GoalIdx;
	m_PfSimStartTick = Context.SimStartTick;
	m_PfAChunkCur = Context.ChunkSize;
	m_PfARefined = Found && !Refined.inputs.empty();
	if(m_PfARefined)
	{
		m_PfARefinedInputs = std::move(Refined.inputs);
		m_PfARefinedPath = std::move(Refined.traj);
		m_PfARefinedSegs = std::move(Refined.hookSegs);
		m_PfARefinedEnd = Context.RootCore;
		PfSeqApplyEnd(m_PfARefinedEnd, Refined);
		m_PfARefinedEndFreeze = Refined.endFreezeTime;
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
			PfCompactNodeSegment(*Context.pSearch);
		if(!done)
		{
			std::sort(pop.begin(), pop.end(), [&](int a, int b) { return PfNodeGet(*Context.pSearch, a).F < PfNodeGet(*Context.pSearch, b).F; });
			if((int)pop.size() > Pop)
				pop.resize(Pop);
			if(pop.empty())
				break;
		}
		if(!done && !pop.empty() && gens % 64 == 0)
		{
			if(Context.LivePrefix && Context.pOwner)
				Context.pOwner->RtPfPublishLivePrefix(Context);
			if(Context.pPreviewPath)
			{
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
	m_PfThread = std::thread(&CBotNet::PfThreadWorker, this);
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
