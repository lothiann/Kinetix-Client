#ifndef GAME_CLIENT_COMPONENTS_BOTNET_H
#define GAME_CLIENT_COMPONENTS_BOTNET_H

#include <base/vmath.h>

#include <engine/client/enums.h>
#include <engine/console.h>
#include <engine/shared/config.h>

#include <game/client/component.h>
#include <game/client/components/kinetix/dummies/dummy_data.h>
#include <game/gamecore.h>
#include <generated/protocol.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

class CCharacter;
class CGameWorld;
struct SMapMotion;
class CHelpersController;
class CRtPfSimulationSnapshot;

// Pathfinder constants
static const int PF_MAX_MAP_SIZE = 2048;

// =========================================================
// Pathfinder tab (Kinetix→Pathfinder) — offline input search
// =========================================================
// State machine:  IDLE (green pathfinding btn) -> RUNNING (red stop btn) -> FINISHED (orange finish btn) -> IDLE
// The worker searches from a captured world while UpdatePathfinder publishes
// the completed or stopped result. The worker also updates the path preview.
// The trajectory is rendered every frame via RenderPathfinderPath(), reusing
// the shared m_KxLineRenderingColor/Alpha/LineSize settings (same as Advanced→Trajectory).
enum EPfState
{
        PF_STATE_IDLE = 0,
        PF_STATE_RUNNING = 1,
        PF_STATE_FINISHED = 2,
};
static const int PF_BACKTRACK_DEPTH = 5;

int PfEffortHookAngles();
int PfEffortAStarWeight();
bool PfEffortScoreDist();
bool PfEffortScoreFlow();
bool PfEffortFreezeSupport();
bool PfEffortFineDeath();

// Per-tick hook segment: tee position + hook attach/fly position at one tick.
// Used by PfSimulateChunk (PfChunkResult) and AStarNode to capture ALL hook
// fire/hold cycles inside a chunk, not just the final state.
struct PfHookSeg
{
        vec2 teePos;
        vec2 hookPos;
};

// The initial sample precedes the first input. Subsequent samples contain
// the input and the resulting state on the same joint world tick.
struct SPfRaceFrame
{
	CNetObj_PlayerInput m_Input{};
	vec2 m_Pos{}, m_Vel{}, m_HookPos{};
	int m_HookState = HOOK_IDLE;
	int m_Weapon = 0;
	int m_FreezeTime = 0;
};

struct SPfRaceTrack
{
	int m_Slot = 0;
	int m_WeaponMask = 0;
	SPfRaceFrame m_Start;
	std::vector<SPfRaceFrame> m_vFrames;
};

// Dynamic hook targets (Pathfinder tab): 36 angular segments covering 360°.
// A segment stores the best (closest) validated hook target of a 90-ray fan
// and is re-validated against the tile it was built on; aiming uses the
// stored world coordinates, not an angle.
struct PfHookTarget
{
        bool Valid = false;
        vec2 SurfacePos = vec2(0, 0); // actual ray/tile intersection
        vec2 AimPos = vec2(0, 0);     // SurfacePos + dir * 0.75 (inside the tile)
        int TileX = 0;
        int TileY = 0;
        float Dist = 0.0f;
};

struct PfHookTargets
{
        PfHookTarget aSeg[36];
        vec2 Origin = vec2(0, 0);
        float HookLength = 380.0f;
        bool Built = false;
};

// v1.56.280: RT Pathfinder hook segment — same as PfHookSeg plus the absolute
// plan tick index it was captured at (used to split future/past hook lines in
// the renderer: segments with tick > playback cursor are still future).
struct RtPfHookSeg
{
        vec2 teePos;
        vec2 hookPos;
        int tick;
};

// =========================================================
// Pathfinder backtracking buffer
// =========================================================
struct PfBacktrackEntry
{
        vec2 pos;
        vec2 vel;
        vec2 hookPos;
        vec2 hookDir;
        int hookState;
        int hookTick;
        int jumped;
        int freezeTime; // m_PfCurFreezeTime at this backtrack point
        float totalFreezeTicks;
        int vPathSize; // m_PfVPath.size() before this chunk was applied
        int chunkCount; // m_PfChunkCount at this backtrack point
        struct Candidate
        {
                std::vector<CNetObj_PlayerInput> inputs;
                std::vector<vec2> traj;
                float score;
                // End state for direct application (avoids re-simulation)
                vec2 endPos, endVel, endHookPos, endHookDir;
                int endHookState, endHookTick, endJumped;
                int endFreezeTime; // bot's m_FreezeTime at end of chunk (0 = not frozen)
                int freezeTicks;
        };
        std::vector<Candidate> candidates; // top-N candidates (dynamic size)
        int numCandidates;
        int usedCandidateIdx;

        PfBacktrackEntry() { Reset(); }
        void Reset()
        {
                pos = vec2(0, 0);
                vel = vec2(0, 0);
                hookPos = vec2(0, 0);
                hookDir = vec2(0, 0);
                hookState = 0;
                hookTick = 0;
                jumped = 0;
                freezeTime = 0;
                totalFreezeTicks = 0.0f;
                vPathSize = 0;
                chunkCount = 0;
                candidates.clear();
                candidates.shrink_to_fit(); // free heap memory after a backtrack run
                numCandidates = 0;
                usedCandidateIdx = -1;
        }
};

// =========================================================
// Helpers preview. The controller owns the verified inputs and absolute clock.
// =========================================================
struct CHelpersPlan
{
        int NumTicks;
        int CurrentTick;
        int ComputeTick;
        std::vector<vec2> vPath;

        CHelpersPlan() { Reset(); }

        void Reset()
        {
                NumTicks = 0;
                CurrentTick = 0;
                ComputeTick = 0;
                vPath.clear();
        }

        bool IsValid() const { return NumTicks > 0; }
};

// =========================================================
// Per-dummy runtime state (position/timing dependent)
// Each inactive dummy has its own instance
// =========================================================
struct CBotNetDummy
{
        // Pathfinder flow
        vec2 m_FlowDir;
        vec2 m_PfHookTile;
        int m_FlowTargetTX, m_FlowTargetTY;
        int m_LastTargetTX, m_LastTargetTY;
        int m_LastBotTX, m_LastBotTY;
        bool m_PathFound;
        bool m_RescueField; // current field is the rescue FMM (flow = field gradient)
        bool m_FlowThroughFreeze; // rescue Phase 2: field intentionally crosses freeze

        // Attack runtime
        int m_HookTickTimer;
        int m_JumpTicks;

        // Stuck detection
        vec2 m_LastPos;
        int m_StuckTicks;

        // PathfinderGo
        bool m_PathfinderGoActive;
        vec2 m_PathfinderGoPos;

        // Random aim timing

        // Helpers preview (input playback belongs to CHelpersController).
        CHelpersPlan m_HelpersPlan;
        bool m_AledOwnsInput;

        // Copy moves
        int m_LastTargetAttackTick;

        // Macro
        bool m_MacroRecording;
        bool m_MacroPlaying;
        int m_MacroCaptureID;
        std::vector<std::string> m_MacroRecordBuffer;
        std::vector<std::string> m_MacroPlayLines;
        int m_MacroPlayIndex;
        int m_MacroSleepTicks;
        int64_t m_MacroSleepUntilTick;
        int64_t m_LastMacroRecordTick;
        int m_LastRecordedDir;
        int m_LastRecordedJump;
        int m_LastRecordedHook;
        int m_LastRecordedFire;
        int m_LastRecordedAimX;
        int m_LastRecordedAimY;
        int m_LastRecordedWeapon;

        CBotNetDummy() { Reset(); }

        void Reset()
        {
                m_FlowDir = vec2(0, 0);
                m_PfHookTile = vec2(0, 0);
                m_FlowTargetTX = m_FlowTargetTY = -1;
                m_LastTargetTX = m_LastTargetTY = -1;
                m_LastBotTX = m_LastBotTY = -1;
                m_PathFound = false;
                m_RescueField = false;
                m_FlowThroughFreeze = false;
                m_HookTickTimer = 0;
                m_JumpTicks = 0;
                m_LastPos = vec2(0, 0);
                m_StuckTicks = 0;
                m_PathfinderGoActive = false;
                m_PathfinderGoPos = vec2(0, 0);
                m_HelpersPlan.Reset();
                m_AledOwnsInput = false;
                m_LastTargetAttackTick = -1;
                m_MacroRecording = false;
                m_MacroPlaying = false;
                m_MacroCaptureID = -1;
                m_MacroPlayIndex = 0;
                m_MacroSleepTicks = 0;
                m_MacroSleepUntilTick = 0;
                m_LastMacroRecordTick = 0;
                m_LastRecordedDir = 0;
                m_LastRecordedJump = 0;
                m_LastRecordedHook = 0;
                m_LastRecordedFire = 0;
                m_LastRecordedAimX = 0;
                m_LastRecordedAimY = 0;
                m_LastRecordedWeapon = -1;
        }

        void ResetMacroBuffers()
        {
                m_MacroRecordBuffer.clear();
                m_MacroPlayLines.clear();
                m_MacroPlayIndex = 0;
                m_MacroSleepTicks = 0;
                m_MacroSleepUntilTick = 0;
        }
};

class CGameWorld;
class IHttpRequest;

// =========================================================
// KxPfGMap — flat open-addressing hash map for the A* BestG table
// (state key → best known G). Replaces std::unordered_map on the hot
// path: linear probing, power-of-two capacity, grows at ~70% load.
// Key 0 is the empty sentinel and is remapped to 1. Same contract as
// the unordered_map it replaces: worker-thread-only, cleared while
// the search thread is stopped.
// =========================================================
class KxPfGMap
{
public:
	~KxPfGMap() { Clear(); }
	void Clear()
	{
		delete[] m_pKeys;
		delete[] m_pVals;
		m_pKeys = nullptr;
		m_pVals = nullptr;
		m_Cap = 0;
		m_Mask = 0;
		m_Size = 0;
	}
	void Reserve(size_t Slots)
	{
		size_t Cap = 1024;
		while(Cap * 7 / 10 < Slots)
			Cap <<= 1;
		if(Cap <= m_Cap)
			return;
		Grow(Cap);
	}
	const float *Find(uint64_t Key) const
	{
		if(!m_pKeys)
			return nullptr;
		Key = Key ? Key : 1;
		size_t Idx = Key & m_Mask;
		while(true)
		{
			uint64_t K = m_pKeys[Idx];
			if(K == 0)
				return nullptr;
			if(K == Key)
				return &m_pVals[Idx];
			Idx = (Idx + 1) & m_Mask;
		}
	}
	void Set(uint64_t Key, float Val)
	{
		if(!m_pKeys || (m_Size + 1) * 10 > m_Cap * 7)
			Grow(m_pKeys ? m_Cap << 1 : 1024);
		Key = Key ? Key : 1;
		size_t Idx = Key & m_Mask;
		while(true)
		{
			uint64_t K = m_pKeys[Idx];
			if(K == 0)
			{
				m_pKeys[Idx] = Key;
				m_pVals[Idx] = Val;
				m_Size++;
				return;
			}
			if(K == Key)
			{
				m_pVals[Idx] = Val;
				return;
			}
			Idx = (Idx + 1) & m_Mask;
		}
	}
	size_t Size() const { return m_Size; }

private:
	void Grow(size_t NewCap)
	{
		if(NewCap <= m_Cap)
			NewCap = m_Cap ? (m_Cap << 1) : 1024;
		uint64_t *pOldKeys = m_pKeys;
		float *pOldVals = m_pVals;
		const size_t OldCap = m_Cap;
		m_pKeys = new uint64_t[NewCap];
		m_pVals = new float[NewCap];
		for(size_t i = 0; i < NewCap; i++)
			m_pKeys[i] = 0;
		m_Cap = NewCap;
		m_Mask = NewCap - 1;
		m_Size = 0;
		for(size_t i = 0; i < OldCap; i++)
		{
			if(pOldKeys[i])
				Set(pOldKeys[i], pOldVals[i]);
		}
		delete[] pOldKeys;
		delete[] pOldVals;
	}
	uint64_t *m_pKeys = nullptr;
	float *m_pVals = nullptr;
	size_t m_Cap = 0;
	size_t m_Mask = 0;
	size_t m_Size = 0;
};

// =========================================================
// CBotNet — botnet component (all inactive dummies)
// =========================================================
struct PfChunkResult;

class CBotNet : public CComponent
{
public:
        // --- Shared settings (same for all dummies) ---
        // v1.56.171 BUG9: all kx_ on/off + numeric settings moved to MACRO_CONFIG_INT
        // cvars in config_variables.h. CBotNet no longer holds them as members.
        bool m_TargetList[128];
        bool m_BotsList[128];
        bool m_RescueList[128];
        // Which dummy slots act as helpers (parsed from the "Dummy IDs" field).
        bool m_HelpersDummyList[MAX_DUMMIES];

        // v1.56.171 BUG9: previous cvar values for change-detection in OnUpdate.
        // When a cvar transitions 1→0, we run the side effects that used to live
        // in the old Con-handlers (ResetDummyInputs, KinoCache.Reset, etc.).
        int m_PrevKxHelpers = 0;
        int m_PrevKxRescue = 0;
        int m_PrevKxCopyMoves = 0;
        // v1.56.258: m_PrevKx* members for removed legacy attack cvars deleted.

        // String buffers for UI input fields (comma-separated IDs)
        char m_aTargetIDsStr[256];
        char m_aBotsIDsStr[256];
        char m_aRescueIDsStr[256];
        char m_aHelpersDummyIDsStr[256];
        std::unique_ptr<CHelpersController> m_pHelpersController;

        // Pathfinder tab (Kinetix→Pathfinder) — chunk-based mini TAS maker.
        // State machine driven by m_PfState; trajectory in m_PfVPath.
        // m_PfStartPos = active-player position when RUNNING started (for re-anchor).
        // m_PfChunkCount = chunks generated so far.
        // m_PfFlowField = multi-source BFS distance field to ALL finish tiles.
        int m_PfState;                  // EPfState
        int m_PfChunkCount;             // chunks generated this run
        vec2 m_PfStartPos;              // active-player pos at run start
        vec2 m_PfCurPos;                // current sim position (end of last chunk)
        vec2 m_PfCurVel;                // current sim velocity
        int m_PfCurHookState;           // current sim hook state
        vec2 m_PfCurHookPos;            // current sim hook position
        vec2 m_PfCurHookDir;            // current sim hook direction
        int m_PfCurHookTick;            // current sim hook tick counter
        int m_PfCurFreezeTime;          // current sim freeze time
        int m_PfCurJumped;              // current sim jump flags
        int m_PfTickCounter;            // throttle: counts ticks until next chunk (perf% spread)
        std::vector<vec2> m_PfVPath;    // accumulated trajectory (start..current)
        std::vector<vec2> m_PfFinishTiles; // cached finish tile centers (multi-source BFS sources)
        float *m_PfFlowField;           // BFS distance field to nearest finish (32px tiles)
        float *m_PfScoreField = nullptr; // BFS distance field 4× resolution (8px cells) for distance reduction scoring
        int m_PfScoreFieldW = 0;        // score field width (m_MapWidth * 4)
        int m_PfScoreFieldH = 0;        // score field height (m_MapHeight * 4)
        int m_PfTotalFreezeTicks;       // running total for dynamic freeze penalty
        PfBacktrackEntry m_PfBacktrack[PF_BACKTRACK_DEPTH];
        int m_PfBacktrackIdx;           // stack index (next write position, capped at PF_BACKTRACK_DEPTH)

        // ── State-Lattice A* (v1.56) ──
        struct PfAState
        {
                vec2 Pos;
                vec2 Vel;
                vec2 HookPos;
                vec2 HookDir;
                int HookState;
                int HookTick;
                int Jumped;
                int JumpedTotal;
        };
        struct AStarNode
        {
                PfAState Core;
                int FreezeTime;
                bool Grounded;
                float G, H, F;
                int ParentIdx;   // -1 = root
                int PrimIdx;     // -1 = root, 0 = frozen fast-forward, >=1 = 1+packed single-tick input
                int PrimTicks;
                int TickOffset;
                // Exact hook-fire aim (vector relative to the parent's Pos)
                // captured when the child was simulated. The hook target cache
                // is live and changes over time, so reconstruction must replay
                // the exact input the search validated, not re-derive it
                // from a segment index.
                int AimX = 0;
                int AimY = 0;
                int FreezeChainTicks = 0;
                int ForbiddenChainTicks = 0;
                std::vector<vec2> Traj; // frozen fast-forward only; single-tick nodes derive parent.Pos → Pos
                std::vector<CNetObj_PlayerInput> Inputs; // frozen fast-forward only; single-tick decodes from PrimIdx
                // Hook segments, frozen fast-forward only (single-tick derives the grab seg from states).
                std::vector<PfHookSeg> HookSegs;
        };
        // Per-64px-cell hook target cache for the tree searches. Nodes far from
        // the run start have no targets if one global cache is reused, so every
        // cell gets its own cache built on first visit (worker-owned, no
        // locking needed). FIFO-evicted above the cap.
        struct PfHookCell
        {
                PfHookTargets Targets;
        };
        // v6.15: segmented compressed node store. Every PF_NODE_SEG_SIZE nodes
        // the active tail is deep-serialized and LZ4-compressed into a segment
        // (nodes are immutable after push, so old segments never change); the
        // active vector only ever holds the newest <=1M nodes. Reads of old
        // nodes go through PfNodeGet() which decompresses into a small LRU
        // cache (guarded by the per-run search-state mutex).
        static constexpr int PF_NODE_SEG_SIZE = 1000000;
        struct KxPfOpenEnt
        {
                int Idx;
                float F, H;
        };
        struct KxPfNodeSer
        {
                PfAState Core;
                int FreezeTime;
                bool Grounded;
                float G, H, F;
                int ParentIdx, PrimIdx, PrimTicks, TickOffset, AimX, AimY;
                int FreezeChainTicks, ForbiddenChainTicks;
                int TrajCount, InputsCount, SegsCount;
        };
        struct KxPfNodeSeg
        {
                int BaseIdx = 0;   // global index of the first node in the segment
                int NodeCount = 0;
                std::vector<uint8_t> Data; // LZ4 block
                size_t RawSize = 0;        // uncompressed size (deserialization bound)
        };
        struct KxPfNodeSegCache
        {
                int SegIdx = -1; // index into the search-state segments, -1 = empty slot
                std::vector<AStarNode> Nodes;
        };
        // Per-run mutable A*/Beam storage. A second instance can be owned by
        // another pathfinder without sharing nodes, frontier, caches, or G maps.
        struct PfAStarSearchState
        {
                std::unordered_map<uint64_t, PfHookCell> m_HookCells;
                std::vector<uint64_t> m_HookCellOrder;
                size_t m_HookCellOrderHead = 0;
                std::vector<AStarNode> m_Nodes; // active tail: global indices >= m_SegTotal
                std::vector<KxPfOpenEnt> m_Open; // heap with stored (F, H)
                std::vector<KxPfOpenEnt> m_BeamReserve;
                std::vector<KxPfNodeSeg> m_Segs;
                int m_SegTotal = 0;
                KxPfNodeSegCache m_SegCache[2];
                size_t m_SegCacheClock = 0;
                mutable std::mutex m_SegMutex;
                KxPfGMap m_BestG;
                bool m_Greedy = false;
                bool m_GreedyTried = false;
                std::vector<KxPfOpenEnt> m_OpenBackup;
                KxPfGMap m_GreedyG;
        };
        PfAStarSearchState m_PfSearch;
        // Display only: no inputs, simulation worlds or pointers into a worker's frontier.
        struct SPfSearchPreview
        {
                static constexpr int INTERVAL_MS = 20;
                static constexpr int MAX_BRANCHES = 24;
                static constexpr int TAIL_TICKS = 24;
                double m_Time = 0.0;
                std::vector<vec2> m_vAttempt;
                std::vector<std::pair<vec2, vec2>> m_vBranches;
                std::array<vec2, MAX_BRANCHES> m_aTips;
                int m_Tips = 0;

                bool TakeTip(vec2 Tip);
                void AddSegment(vec2 From, vec2 To);
        };
        using TPfPreviewFrames = std::array<std::shared_ptr<const SPfSearchPreview>, 5>;
        std::atomic<bool> m_aPfWantBranches[2]{};
        void PfPublishSearchPreview(bool RealTime, uint64_t RunId, SPfSearchPreview &&Preview);
        TPfPreviewFrames PfGetSearchPreview(bool RealTime);
        void RenderPfSearchPreview(const TPfPreviewFrames &Frames, bool ShowBranches, bool ShowAttempt, float Alpha, int Played = 0);
        struct SPfUiStats
        {
                enum class ERacelinePhase
                {
                        NONE,
                        SHOTGUN,
                        GRENADE,
                        RETAKE,
                        RETAKE_GRENADE,
                };
                bool Running = false;
                bool Finished = false;
                bool Started = false;
                bool ReachedFinish = false;
                float Percent = 0.0f;
                int DoneTiles = 0;
                int TotalTiles = 0;
                double Time = 0.0;
                double RaceTime = -1.0;
                double GenerationTime = 0.0;
                double Eta = -1.0;
                uint64_t Nodes = 0;
                uint64_t Expansions = 0;
                uint64_t MemoryBytes = 0;
                uint64_t RawMemoryBytes = 0;
                uint64_t Compressions = 0;
                uint64_t RunId = 0;
                ERacelinePhase RacelinePhase = ERacelinePhase::NONE;
                int RetakePass = 0;
                int VerifiedShots = -1;
        };
        struct SRtPfExternalInput;
        struct SPfParticipant
        {
                int m_Slot;
                int m_ClientId;
        };
        struct PfAStarRunContext
        {
                PfAStarSearchState *pSearch = nullptr;
                CGameWorld *pBaseWorld = nullptr;
                CGameWorld *pSimWorld = nullptr;
                CGameWorld **ppSimWorld = nullptr;
                std::unique_ptr<CGameWorld> *ppOwnedSimWorld = nullptr;
                int LocalID = -1;
                std::vector<SPfParticipant> m_vParticipants; // empty for Gores, RT and TAS preparation
                int SimStartTick = 0;
                PfAState RootCore{};
                int RootFreeze = 0;
                int RootJumpedTotal = 0;
                const std::vector<vec2> *pGoalTiles = nullptr;
                const float *pFlowField = nullptr;
                const unsigned char *pForbiddenGrid = nullptr;
                const unsigned char *pCustomFinishGrid = nullptr;
                // Outside paint is local to a world tile, unlike the repeating game layer.
                std::vector<vec2> vOutsideForbidden;
                std::vector<vec2> vOutsideFinish;
                int MapWidth = 0;
                int MapHeight = 0;
                vec2 TargetPoint = vec2(0.0f, 0.0f);
                bool TargetValid = false;
                float GoalRadius = 0.0f;
                bool ExactGoal = false;
                vec2 ExactGoalPos = vec2(0.0f, 0.0f);
                int GoalIdx = -1;
                int Algorithm = 0;
                // Independent of the legacy search used by TAS exact goals.
                bool Raceline = false;
                bool UseWeapons = false;
                int Effort = 0;
                int BeamWidth = 0;
                int Weight = 100;
                int NodeBudget = 0;
                int RheaPopulation = 128;
                int RheaGenerations = 10;
                int MctsIters = 300;
                int HookAngles = 24;
                bool LegacyPreview = false;
                // Optional path to the best open node for live search preview.
                std::vector<vec2> *pPreviewPath = nullptr;
		std::mutex *pPreviewMutex = nullptr;
                // RT may expose a bounded, provisional prefix of the current
                // best tree branch. Already-sent inputs are immutable.
		bool LivePrefix = false;
		CBotNet *pOwner = nullptr;
		int LiveBufferLimit = 0;
                bool WholeFinishTile = false;
                int FreezeSupport = 0;
                int FastSim = 1;
                int ChunkSize = 8;
                int PolishPasses = 0;
                // Native search workers, shared by ordinary and real-time planning.
                int Threads = 0;
                int Performance = 100;
                int *pExpandCount = nullptr;
                std::atomic<float> *pBestH = nullptr;
                float *pRootH = nullptr;
                std::mutex *pDataMutex = nullptr;
                std::atomic<bool> *pCancel = nullptr;
                std::atomic<bool> *pRebuildPending = nullptr;
                // Optional tile distance to the RT worker's coarse grid path.
                static constexpr int GRID_PATH_TOLERANCE = 1;
                const uint8_t *pGridPathDistance = nullptr;
                // Captured on the main thread for the persistent RT worker.
                int RtBudgetMs = 8;
                int RtPerformance = 100;
                int RtMemoryMb = 256;
                int RtCommitTicks = 3;
                bool RtPlayerPrediction = true;
                const std::vector<SRtPfExternalInput> *pRtExternalInputs = nullptr;
                // Telemetry is opt-in for the tab and RT; other search callers
                // retain their existing state and do not publish UI statistics.
                uint64_t InfoRunId = 0;
        };
	struct SRtPfExternalInput
	{
		int ClientId = -1;
		int Tick = -1; // -1: held local/dummy input, dispatched before remote pre-inputs
		CNetObj_PlayerInput Input{};
	};
        struct RtPfAStarContext
        {
                PfAStarSearchState Search;
                PfAStarRunContext Run;
                std::unique_ptr<CGameWorld> BaseWorld;
                std::unique_ptr<CGameWorld> PendingBaseWorld;
                std::unique_ptr<CGameWorld> SimWorld;
                std::vector<vec2> GoalTiles;
                std::vector<SRtPfExternalInput> ExternalInputs;
                std::vector<float> FlowField;
                std::vector<unsigned char> ForbiddenGrid;
                std::vector<unsigned char> CustomFinishGrid;
                int ExpandCount = 0;
                std::atomic<float> BestH{1e18f};
                float RootH = 1e18f;
                std::mutex DataMutex;
                std::unique_ptr<CRtPfSimulationSnapshot> PendingIncrementalSnapshot;
		std::vector<SRtPfExternalInput> PendingIncrementalInputs;
        } m_RtPfAStar;
        int m_PfAGoalIdx;
        bool m_PfAStarted;
	bool m_PfAPathReady;
	int m_PfAExpandCount;
	std::atomic<float> m_PfABestH{1e18f};
	float m_PfAHRoot = 1e18f;
	// v6.15: event-chunked rollout + per-tick refinement.
	int m_PfAChunkCur = 8; // active chunk ladder value (worker-managed, halved on failure)
	bool m_PfRunFreezeSupport = false;
	bool m_PfARefined = false;
	std::vector<CNetObj_PlayerInput> m_PfARefinedInputs;
	std::vector<vec2> m_PfARefinedPath;
	std::vector<PfHookSeg> m_PfARefinedSegs;
	PfAState m_PfARefinedEnd;
	int m_PfARefinedEndFreeze = 0;
	int m_PfUiBestDone = 0;
	int m_PfUiBestTotal = 0;
        std::vector<CNetObj_PlayerInput> m_PfFullInputs;
        std::shared_ptr<const std::vector<SPfRaceTrack>> m_pPfRaceTracks;
        size_t m_PfFullInputsIdx;
        // v6.18: TAS dummy preparation borrows the tab Pathfinder and gives it
        // a ±1-unit exact goal. Normal Pathfinder runs leave this disabled and
        // use the map's finish tiles or the custom finish selection.
        bool m_PfUseExactGoal = false;
        vec2 m_PfExactGoal = vec2(0.0f, 0.0f);

        // v1.57: Threaded pathfinder — A* search runs in a background thread.
        // m_PfBaseWorld = pristine snapshot of PredictedWorld (taken in PfResetRun
        //   on the main thread). Worker reads from this; never touches GameClient().
        // m_PfLocalID = LocalClientId captured at snapshot time.
        // m_PfThreadResult: 0=running, 1=goal found, -1=failed/cancelled.
        // m_PfDataMutex: protects m_PfVPath (written by worker, read by renderer).
        CGameWorld *m_PfBaseWorld = nullptr;
        CGameWorld *m_PfSimWorld = nullptr;
        int m_PfSimStartTick = 0;
        std::shared_ptr<const std::vector<SMapMotion>> m_pPfMapTimeline;
        int m_PfLocalID = -1;
        std::thread m_PfThread;
        std::atomic<bool> m_PfThreadRunning{false};
        std::atomic<bool> m_PfThreadCancel{false};
        std::atomic<int> m_PfThreadResult{0};
        std::mutex m_PfDataMutex;
        std::vector<PfHookSeg> m_PfVHookSegs;
        std::vector<vec2> m_PfVPathRender;
        std::vector<PfHookSeg> m_PfVHookSegsRender;
        std::vector<std::pair<vec2, vec2>> m_PfVBranchSegsRender;

	int m_PfEditorMode = 0;
	bool m_PfEditFireHeld = false;
	bool m_PfEditHookHeld = false;
	bool m_PfEditCleaned = false;
	double m_PfGenStartTime = 0.0;
	double m_PfGenEndTime = 0.0;
	int m_PfGenLastState = 0;
	bool m_PfSpecFollow = false;
	bool m_PfSpecWasInSpec = false;
	bool m_PfSpecCamInit = false;
	vec2 m_PfSpecCamPos = vec2(0.0f, 0.0f);

	// =========================================================
	// ── Real-Time Pathfinder ──
	// Runs the shared Pathfinder tree search on a worker, then plays a verified
	// route through CControls::SnapInput. Reconstruct rebuilds the search root
	// from the live predicted state when the route diverges.
	// =========================================================
	int m_RtPfState = 0; // 0 = idle, 1 = running (no FINISHED state)
	// Worker thread (own world snapshot + sim world, like the A* worker).
	int m_RtPfLocalID = -1;
	int m_RtPfRunMode = 0;
	int m_RtPfBufferLimit = 0;
	int m_RtPfEffortSetting = -1;
	std::thread m_RtPfThread;
	std::atomic<bool> m_RtPfThreadRunning{false};
	std::atomic<bool> m_RtPfThreadCancel{false};
	std::atomic<bool> m_RtPfRebuildPending{false}; // root request: main posts the live state, worker re-anchors its chain
	std::atomic<bool> m_RtPfSearchDone{false};     // current root's search completed (success or exhaustion)
	bool m_RtPfAnchorPosted = false;               // one search attempt per anchor; prevents per-tick RT search starvation
	std::mutex m_RtPfDataMutex; // guards the plan + the worker-to-main mailbox
	std::condition_variable m_RtPfBufferChanged;
	bool m_RtPfFollowing = false; // only a rolling point plan may discard played packets
	// The plan — written ONLY by the main thread (UpdateRtPathfinder commits
	// the chunks the worker generates).
	std::vector<CNetObj_PlayerInput> m_RtPfInputs; // inputs[m] applied at plan tick m
	std::vector<vec2> m_RtPfPath;                  // path[0] = plan start pos, path[m+1] = pos after tick m
	std::vector<RtPfHookSeg> m_RtPfHookSegs;       // planned hook segments (future, absolute tick idx)
	int m_RtPfPlayIdx = 0;                         // next input to send
	bool m_RtPfReady = false;                      // playback gate: the tail is buffered to Future Ticks before (re)starting
	int m_RtPfAnchorTick = -1;                     // tick whose state the posted plan root describes — playback resumes at AnchorTick+1 only (freshness check)
	// Root request payload (main thread fills, worker consumes).
	PfAState m_RtPfRebuildCore;
	int m_RtPfRebuildFreeze = 0;
	vec2 m_RtPfTargetPoint = vec2(0.0f, 0.0f); // target snapshot, protected by m_RtPfDataMutex
	bool m_RtPfTargetValid = false;
	int64_t m_RtPfFreeCamLastCheck = 0;
	// Worker-to-main mailbox: the generated path data (the worker writes
	// ONLY this; the main thread commits it to the plan).
	bool m_RtPfOutValid = false;
	int m_RtPfOutTruncateTo = -1;
	std::vector<CNetObj_PlayerInput> m_RtPfOutInputs;
	std::vector<vec2> m_RtPfOutPath;
	std::vector<RtPfHookSeg> m_RtPfOutSegs;
	// Live during-search preview (guarded by m_RtPfDataMutex): path to the best
	// open node while the worker is still searching; drawn until the verified
	// plan has its first segment.
	std::vector<vec2> m_RtPfPreviewPath;
	int m_RtPfLastProcessedTick = -1; // per-tick gate for OnUpdate processing
	int m_RtPfLastInputTick = -1;     // tick that actually received a route input
	int m_RtPfLastInputIdx = -1;
	// Per-input state checks for the incremental simulator. The worker owns
	// its tree; only these compact playback checks cross the mailbox.
	std::vector<PfAState> m_RtPfExpectedStates;
	std::vector<int> m_RtPfExpectedFreeze;
	std::vector<PfAState> m_RtPfOutStates;
	std::vector<int> m_RtPfOutFreeze;
	std::atomic<int> m_RtPfWorkTick{-1};
	std::atomic<bool> m_RtPfFreshRootRequested{false};
	std::array<int, 10> m_RtPfSimulationConfig{};
	std::vector<SRtPfExternalInput> m_RtPfModelInputs; // main-thread copy of the epoch's external input schedule
	std::vector<int> m_RtPfModelContext; // effective physics settings, tuning and player membership
	struct SRtPfRootStamp
	{
		uint64_t Epoch = 0;
		int Tick = -1;
		int Offset = -1;
		PfAState State{};
		int Freeze = 0;
	};
	uint64_t m_RtPfEpoch = 0; // guarded with the root request and mailbox
	uint64_t m_RtPfInfoRunId = 0; // same root-request mutex, separate from the worker's Run
	std::vector<CNetObj_PlayerInput> m_RtPfStartupInputs; // actual braking inputs at AnchorTick + index + 1
	SRtPfRootStamp m_RtPfOutRoot;
	SRtPfRootStamp m_RtPfStartRoot;
	bool m_RtPfStartPending = false; // initial capture waits for completed prediction
	int m_RtPfLastSentTick = -1;
	CNetObj_PlayerInput m_RtPfLastSentInput{};
	// Already reproduced history (rendered by Show Previous Path with alpha/2).
	std::vector<vec2> m_RtPfPassedPath;
	std::vector<RtPfHookSeg> m_RtPfPassedHookSegs;
	int m_RtPfPrevHookState = 0; // hook grab transition detection during playback
	// Own flow field (separate from the Pathfinder tab's m_PfFlowField).
	float *m_RtPfFlowField = nullptr;
	std::vector<vec2> m_RtPfFinishTiles; // natural finish tile centers
	// SEPARATE tile editor (forbidden zones + custom finish) for RT Pathfinder.
	std::vector<vec2> m_RtPfForbiddenTiles;
	std::vector<vec2> m_RtPfCustomFinishTiles;
	unsigned char *m_pRtForbiddenGrid = nullptr;
	unsigned char *m_pRtCustomFinishGrid = nullptr;
	int m_RtPfEditorMode = 0; // 0 = off, 1 = forbidden editor, 2 = finish editor
	bool m_RtPfEditFireHeld = false;
	bool m_RtPfEditHookHeld = false;
	bool m_RtPfEditCleaned = false;

        std::vector<vec2> m_PfForbiddenTiles;
        std::vector<vec2> m_PfCustomFinishTiles;
        unsigned char *m_pForbiddenGrid = nullptr;
        unsigned char *m_pCustomFinishGrid = nullptr;

        // Per-dummy runtime state
        CBotNetDummy m_aDummies[MAX_DUMMIES];

        // v6.7: Smart Copy Moves — per-dummy allow list. Trigger mode: captured
        // once when copy moves (or the smart gate) is enabled; Always mode:
        // recomputed every tick. Checked by the copy-moves loop in controls.cpp.
        bool m_aSmartCopyAllow[MAX_DUMMIES];
        int m_PrevClDummyCopyMoves = -1; // -1 = first OnUpdate captures immediately
        int m_PrevKxSmartCopyMoves = 0;

        // v6.7: Smart Dummy Switch "Without Repeat" — dummy slots already
        // visited this round (cleared when every candidate was visited once).
        int m_aSdsVisited[MAX_DUMMIES];
        int m_SdsVisitedCount = 0;

        // v6.7: last-active dummy sequence for the "Last Active" sort. Slot D's
        // value = order in which D last became the active dummy (-1 = never;
        // higher = more recent).
        int m_ActiveSeqCounter = 0;
        int m_aDummyActiveSeq[MAX_DUMMIES];
        int m_PrevActiveSeqDummy = -1;

        // Kinetix Dummy Manager (v1.56.282): per-dummy profiles + proxies.
        // Exposed as runtime commands (dummy%d_* / kx_dummy_limit), persisted
        // to kinetix_dummies.cfg — deliberately NOT in g_Config.
        CDummyData m_Dummy;

        // Map grid (shared — same map for all)
        int m_MapWidth;
        int m_MapHeight;
        unsigned char *m_pMapGrid;
        unsigned char *m_pFrontGrid;
        bool m_MapGridLoaded;
        char m_aLastMapName[256];
        float *m_pfDist;
        unsigned char *m_pfFreezeDist; // BFS route distance to nearest freeze, 255 = none in reach

        CBotNet();
        ~CBotNet();

        int Sizeof() const override { return sizeof(*this); }
        void OnConsoleInit() override;
        void OnUpdate() override;
        void OnRender() override;
        void OnReset() override;
        void OnShutdown() override;
        void OnMapLoad() override;
        bool OnInput(const IInput::CEvent &Event) override;

        // Process one inactive dummy
        void ProcessDummy(int Dummy);

        // v6.9: AledBot — plan/replay hammer inputs that unfreeze a frozen dummy
        // in the first non-freeze tile. Returns true when it owns this tick.
        bool ProcessAledBot(CGameClient *pGame, CNetObj_PlayerInput *pInput, int Dummy, CBotNetDummy &State, int LocalID);

        // Helpers capture completed prediction; playback owns the final packet.
        void UpdateHelpersController();
        void OnHelpersPrediction();
        bool ApplyHelpersInput(int Dummy, CNetObj_PlayerInput *pInput);

        // Check if botnet is active for a specific dummy
        bool IsDummyActive(int Dummy) const;

        // Reset inputs for a specific dummy
        void ResetDummyInputs(int Dummy);

        // Sync ID list string <-> bool array
        void SyncIDsToStr(const bool *pList, char *pStr, int StrSize);
        void SyncStrToIDs(const char *pStr, bool *pList);
        void SyncStrToDummyIDs(const char *pStr, bool *pList); // dummy slots (empty = all)
        bool IsHelpersDummy(int Dummy); // listed slot AND not the current dummy

        void ApplyMoonwalk(CNetObj_PlayerInput &Input, const CNetObj_PlayerInput &Last, bool Left, bool Right);
        void ApplyQuickStop(CNetObj_PlayerInput &Input, float VelocityX, bool CanMove, bool Grounded);
        CNetObj_PlayerInput JetRide(CNetObj_PlayerInput Input);
        CNetObj_PlayerInput HookRide(CNetObj_PlayerInput Input);
        bool UpdateFastInput();
        const CNetObj_PlayerInput &FastInput() const { return m_FastInput; }
        void UpdateFunctions();

        vec2 m_JetRidePos = vec2(0, 0);
        bool m_JetRideActive = false;
        vec2 m_HookRidePos = vec2(0, 0);
        bool m_HookRideActive = false;
        CNetObj_PlayerInput m_FastInput{};
        int64_t m_LastTeamAttempt = 0;
        int64_t m_AntiAfkStarted = 0;
        bool m_AntiAfkNegative = false;
        bool m_AutoVoted = false;
        char m_aAutoVoteDescription[256] = "";
        int m_AutoVoteLastSeconds = -1;
        int64_t m_LastKickAttempt = 0;
        bool m_VerifyRequested = false;
        int m_VerifyFailures = 0;
        std::shared_ptr<IHttpRequest> m_pVerifyRequest;

        // Pathfinder (shared map, per-dummy flow)
        void LoadMapGrid();
        bool IsTileWalkable(int tx, int ty);
        bool IsTileFreeze(int tx, int ty);
        void ComputePathfinder(int botTX, int botTY, int targetTX, int targetTY, CBotNetDummy &State);
        // Route distance to the nearest freeze tile for the whole grid:
        // multi-source BFS from freeze tiles through walkable tiles only
        // (walls are never crossed).  255 = no freeze in reach.  Feeds the
        // A* danger cost and the survival retreat.
        void ComputeFreezeDistField();
        bool HasLineOfSightTiles(int r1, int c1, int r2, int c2);
        void ComputeFlowForTile(int r, int c, CBotNetDummy &State);
        void GetMovementFromFlow(const CBotNetDummy &State, bool &outLeft, bool &outRight, bool &outJump);

        void RenderPackage(int Dummy);
        void RenderVectorField();

        // Pathfinder tab (Kinetix→Pathfinder).
        void UpdatePathfinder();            // called from OnUpdate; publishes worker results
        void RenderPathfinderPath();        // called from OnRender; draws m_PfVPath like RenderPackage
        void PfResetRun();                  // clear vPath + sim state (start fresh from active player)
        bool PfResetRunForDummy(vec2 Start, int ClientId); // same tab solver from an arbitrary dummy start (false = failed to start)
        bool PfAtGoal(const vec2 &Pos) const;              // exact (±1 unit) or normal tile goal test
        vec2 PfGoalPos(const std::vector<vec2> &vFinishes, const vec2 &Pos) const;
        void PfClearSearchState();          // BUG4 v1.56.165: release A*/RHEA buffers (safe from any state)
        void PfPasteToTas();                // kx_pf_paste: paste the found path into TAS Playground
        void UpdateLaserUnfreeze();         // called from OnUpdate; predictive laser self-unfreeze
        void ApplyPlaygroundLaserUnfreeze(CGameWorld &World, int LocalId, CNetObj_PlayerInput &Input, vec2 Mouse);
        bool ApplyPlaygroundAled(CGameWorld &World, int Dummy, int ActorId, CNetObj_PlayerInput &Input, const CNetObj_PlayerInput &Prev);
        void ResetPlaygroundAled();
        void RenderLaserUnfreezePath();     // called from OnRender; draws successful laser path with fade
        void UpdateFakeAim();               // called from OnUpdate; fake aim for fun
        // v1.56.151: Fly Ride — pilot (active dummy) hooks/hammers nearest dummy.
        // WASD moves anchor point. Called from OnUpdate (per-frame); anchor update gated per-tick.
        void UpdateFlyRide();
        void RenderFlyRideAnchor(); // called from OnRender — draws red semi-transparent tile at anchor
        int m_FlyRideLastAnchorTick = -1;   // last tick anchor was updated (per-tick gate)
        bool m_FlyRideWasActive = false;    // for init-on-enable + cleanup-on-disable
        vec2 m_FlyRideAnchor = vec2(0, 0);  // anchor point (pilot pos at enable; WASD moves it)
        int m_FlyRidePilotDir = 0;          // -1 left, 0 none, +1 right (read by CControls::SnapInput)
        int m_FlyRidePilotHook = 0;         // 0 or 1 (read by CControls::SnapInput)
        int m_FlyRideTargetDummy = -1;      // nearest dummy index (for cleanup)
        void UpdateTripleFly();
        // v1.56.262: Admin Alarm — chat alert when an RCON admin is on the server.
        void UpdateAdminAlarm();
        bool m_TripleFlyWasActive = false;
        int m_TripleFlyDummy = -1;
        bool m_TripleFlyHooking = false;
        // v6.18: TAS playground triple fly state — the acting dummy holds a hook
        // on the sandbox target; the sandbox keeps its own dummy/hooking pair.
        int m_PgTripleFlyDummy = -1;
        bool m_PgTripleFlyHooking = false;
        bool ApplyPlaygroundTripleFly(CGameWorld &World, int Dummy, int ActorId, int MainId, CNetObj_PlayerInput &Input);

        // Laser unfreeze path storage (for Show attempt rendering)
        std::vector<vec2> m_LaserUnfreezePath;
        int64_t m_LaserUnfreezePathTime = 0;
        void PfComputeFlowField(const vec2 &StartPos, bool IgnoreForbidden = false); // multi-source BFS to all finish tiles -> m_PfFlowField
        void PfGetUiStats(bool &outRunning, bool &outFinished, float &outPercent, int &outDoneTiles,
                int &outTotalTiles, double &outElapsedSec, double &outEtaSec,
                double &outPathTimeSec, double &outGenTimeSec);
        // Main-thread read: copies a published snapshot, never native search
        // containers. Memory is estimated retained storage, not process RSS.
        void PfGetInfoStats(bool RealTime, SPfUiStats &Stats);
        bool PfBacktrack();              // try alternative candidates from backtrack buffer

        void UpdatePfTileEditor();
        void RenderPfTileEditor();
        bool PfTileCanBeCustomFinish(int tx, int ty);
        void PfAddForbiddenTile(int tx, int ty);
        void PfRemoveForbiddenTile(int tx, int ty);
        void PfAddCustomFinishTile(int tx, int ty);
        void PfRemoveCustomFinishTile(int tx, int ty);
        void PfClearForbiddenTiles();
        void PfClearCustomFinishTiles();
        void PfEditorBeginChange();
        void PfEditorEndChange();
        void PfGenerateTunnel();            // tunnel generator (Path/Map mode) -> forbidden zones
        void RtPfGenerateTunnel();
        const std::vector<vec2> &PfActiveFinishTiles() const
        {
                return m_PfCustomFinishTiles.empty() ? m_PfFinishTiles : m_PfCustomFinishTiles;
        }
        const unsigned char *PfCustomFinishSimGrid() const
        {
                return m_PfCustomFinishTiles.empty() ? nullptr : m_pCustomFinishGrid;
        }

        // --- State-Lattice A* (v1.56) ---
        PfAStarRunContext PfMakeAStarRunContext();
        bool PfAStarInit(PfAStarRunContext &Context);
        bool PfAStarInit();
        int PfAStarStep(PfAStarRunContext &Context);
        int PfAStarStep();               // 0=cont, 1=goal, -1=failed
        // Segmented compressed node store (v6.15): every PF_NODE_SEG_SIZE
        // nodes the active tail is serialized + LZ4-compressed; old nodes are
        // read back through a 2-slot decompressed cache. Nodes are immutable
        // after push, so compaction never changes search results.
        int PfNodeTotal(const PfAStarSearchState &Search) const { return Search.m_SegTotal + (int)Search.m_Nodes.size(); }
        int PfNodeTotal() const { return PfNodeTotal(m_PfSearch); }
	int PfNodeAppend(PfAStarSearchState &Search, AStarNode &&Node);
	int PfNodeAppend(AStarNode &&Node);
	AStarNode PfNodeGet(PfAStarSearchState &Search, int Idx);
	AStarNode PfNodeGet(int Idx);            // by value — no dangling refs into the cache
	void PfCompactNodeSegment(PfAStarSearchState &Search, std::mutex &DataMutex);
	void PfCompactNodeSegment(PfAStarSearchState &Search);
	void PfCompactNodeSegment();             // worker-thread only
	void PfNodeStoreReset(PfAStarSearchState &Search);
	void PfNodeStoreReset();                 // free all segments/cache (search stopped)
        void PfAStarReconstruct();
        // v6.15: event-chunked rollout refinement. PfRefineWindowSearch re-searches
        // one window (chunk edge pair) with an exact per-tick W=1 A* to the SAME
        // bit-exact end state; PfRefineFoundPath slides windows over the found
        // path and replay-verifies the refined package before committing it.
        int PfRefineWindowSearch(PfAStarRunContext &Context, const PfAState &Start, int StartFreeze, bool StartGrounded, int StartTickOffset,
                const PfAState &Target, int TargetFreeze, bool TargetGrounded, bool ToFinish, int NodeBudget, int64_t &TickBudget,
                std::vector<CNetObj_PlayerInput> &OutInputs, std::vector<PfAState> &OutStates);
        bool PfRefineFoundPath(PfAStarRunContext &Context, PfChunkResult &Result);
        bool PfSearchCancelled(const PfAStarRunContext &Context) const;
        bool PfRunSearch(PfAStarRunContext &Context, PfChunkResult &Refined);
        bool PfRunOrdinarySearch(PfAStarRunContext &Context, PfChunkResult &Result);
        static bool PfRunRacelineSearch(PfAStarRunContext &Context, PfChunkResult &Result);
        static void PfPrepareRacelineWorld(CGameWorld &World, int LocalID);
        bool PfRunDDraceSearch(PfAStarRunContext &Context, PfChunkResult &Result, std::vector<SPfRaceTrack> &vTracks);
        void PfBuildNodePath(PfAStarSearchState &Search, int GoalIdx, std::vector<vec2> &vPath, std::vector<PfHookSeg> &vHookSegs);
        void PfBuildNodeInputs(PfAStarSearchState &Search, int GoalIdx, std::vector<CNetObj_PlayerInput> &vInputs);
        void PfAStarUpdatePreview();
        // Live preview for a caller-supplied search (RT worker): same pick as
        // PfAStarUpdatePreview, path written to Context.pPreviewPath.
        void PfAStarUpdatePreviewFor(PfAStarRunContext &Context);
        bool RtPfReplayInputs(PfAStarRunContext &Context, const std::vector<CNetObj_PlayerInput> &vInputs, PfChunkResult &Result);
        void RtPfPublishLivePrefix(PfAStarRunContext &Context, std::vector<CNetObj_PlayerInput> vInputs);
        void RtPfPublishVerifiedPrefix(PfAStarRunContext &Context, const PfChunkResult &Replay);
        // RT live planning: publish a playable prefix from the best open node.
        void PfAStarResimulatePath(int targetIdx);  // re-simulate path root→target, fill m_PfVPath
        float PfAStarHeuristic(const vec2 &pos, const vec2 &endPos);
        // Per-cell dynamic hook target cache (built on the first node in a
        // 64px cell, then re-validated segment by segment on every use).
        const PfHookTargets *PfAStarHookTargetsFor(PfAStarSearchState &Search, const PfAState &core, CCollision *pColl, float hookLength);
        const PfHookTargets *PfAStarHookTargetsFor(const PfAState &core, CCollision *pColl, float hookLength);
        void PfThreadWorker(PfAStarRunContext Context);
        void PfRheaWorker(PfAStarRunContext &Context);
        void PfBmctsWorker(PfAStarRunContext &Context);
        bool PfEvalSequence(const PfAState &cur, int curFreeze, int tickOffset,
                const std::vector<CNetObj_PlayerInput> &inSeq, PfChunkResult &out, bool FastSim = false);
        bool PfEvalSequence(PfAStarRunContext &Context, const PfAState &cur, int curFreeze, int tickOffset,
                const std::vector<CNetObj_PlayerInput> &inSeq, PfChunkResult &out, bool FastSim = false);
        float PfSeqScore(const std::vector<vec2> &vFinishes, const PfChunkResult &res, bool freezeSupport);
        float PfSeqScore(const PfAStarRunContext &Context, const PfChunkResult &res);
        void PfSeqApplyEnd(PfAState &st, const PfChunkResult &res);
        static bool PfRefStateEq(const PfAState &a, const PfAState &b);
        void PfSeqAppend(std::vector<vec2> &fullTraj, std::vector<PfHookSeg> &fullSegs,
                std::vector<CNetObj_PlayerInput> &fullInputs, const PfChunkResult &res, const std::vector<CNetObj_PlayerInput> &inSeq);
        void PfSeqFinalize(PfAState cur, int curFreeze, int tickOffset, std::vector<vec2> &fullTraj,
                std::vector<PfHookSeg> &fullSegs, std::vector<CNetObj_PlayerInput> &fullInputs);
        void PfSeqFinalize(PfAStarRunContext &Context, PfAState cur, int curFreeze, int tickOffset,
                std::vector<vec2> &fullTraj, std::vector<PfHookSeg> &fullSegs,
                std::vector<CNetObj_PlayerInput> &fullInputs);
	void PfThreadStart(std::vector<SPfParticipant> vParticipants);
	void PfThreadStop();
	void PfSpectateStart();
	void PfSpectateStop();
	void PfSpectateReset();
	bool PfSpectateUpdateCamera(vec2 &outCamPos);

	// --- Real-Time Pathfinder (v1.56.280) ---
	void RtPfResetRun(bool PredictionCompleted = false); // start from completed prediction
	void RtPfStop();                        // stop: kill worker + clear all RT state
	void UpdateRtPathfinder(bool PredictionCompleted = false); // playback + reconstruct after prediction
	void RenderRtPathfinderPath();          // OnRender visuals (path/hooks/field/prev path)
	void RtPfThreadWorker();                // planner loop (worker thread)
	void RtPfIncrementalWorker();           // persistent exact-prefix search
	void RtPfCommitSearchOutput();          // main thread, with m_RtPfDataMutex held
	bool RtPfMatchesAnchor(CCharacter &Character) const;
	static bool RtPfMatchesState(CCharacter &Character, const PfAState &Anchor, int Freeze);
	void RtPfComputeFlowField();            // own flow field into m_RtPfFlowField
	const std::vector<vec2> &RtPfActiveFinishTiles() const;
	bool RtPfIsAtFinishPos(const vec2 &Pos) const; // goal test: position on an active finish tile
	void RtPfEnsureEditorGrids();
	void RtPfThreadStop();                  // join the worker + free the sim world
	void RtPfAfterEditorChange();           // invalidate the field, re-anchor if running
	// Live playback: apply the next planned input to the real player.
	// Called from CControls::SnapInput (same slot as the TAS real replay).
        bool ApplyRtPfRealInput(CNetObj_PlayerInput *pInput);
        bool RtPfFakeAimOffset(vec2 *pOffset);
	void UpdateRtPfTileEditor();            // separate RT tile editor (forbidden + finish)
	void RenderRtPfTileEditor();
	bool RtPfTileCanBeCustomFinish(int tx, int ty);
	void RtPfAddForbiddenTile(int tx, int ty);
	void RtPfRemoveForbiddenTile(int tx, int ty);
	void RtPfAddCustomFinishTile(int tx, int ty);
	void RtPfRemoveCustomFinishTile(int tx, int ty);
	void RtPfClearForbiddenTiles();
	void RtPfClearCustomFinishTiles();

        // --- Console commands ---
        static void ConCopyMoves(IConsole::IResult *pResult, void *pUserData);
        static void ConAttackEnable(IConsole::IResult *pResult, void *pUserData);
        static void ConSetMain(IConsole::IResult *pResult, void *pUserData);
        static void ConSetTargets(IConsole::IResult *pResult, void *pUserData);
        static void ConSetBots(IConsole::IResult *pResult, void *pUserData);
        static void ConSetTargetAll(IConsole::IResult *pResult, void *pUserData);
        static void ConAttackDists(IConsole::IResult *pResult, void *pUserData);
        static void ConClientDelay(IConsole::IResult *pResult, void *pUserData);
        static void ConRescueIds(IConsole::IResult *pResult, void *pUserData);
        static void ConPathfinderGo(IConsole::IResult *pResult, void *pUserData);
        // v1.56.258: ConAttackSettings/ConAttackHookDelay/ConStandOnX/ConPathfinder*/
        // ConPathfinderRays*/ConPathfinderSnap/ConPathfinderSps removed.
        static void ConMacroLoad(IConsole::IResult *pResult, void *pUserData);
        static void ConMacroPlay(IConsole::IResult *pResult, void *pUserData);
        static void ConMacroRecord(IConsole::IResult *pResult, void *pUserData);
        static void ConMacroSave(IConsole::IResult *pResult, void *pUserData);
        static void ConMacroCapture(IConsole::IResult *pResult, void *pUserData);

        // v1.56.258: legacy individual toggle commands removed (ConStand/
        // ConAutoAim/ConAutoFire/ConAutoHook/ConMove/ConKillFrz/ConAtkMain/
        // ConHammer/ConSmartDetect/ConSmartRescue/ConAvoidFreeze/ConPfHook/
        // ConKinodynamic/ConKino*).
        static void ConRescue(IConsole::IResult *pResult, void *pUserData);
        static void ConAutoMain(IConsole::IResult *pResult, void *pUserData);
        static void ConSendDummy(IConsole::IResult *pResult, void *pUserData);

        // Pathfinder tab (Kinetix→Pathfinder) console commands
        static void ConPfLive(IConsole::IResult *pResult, void *pUserData);     // kx_pf_live 0|1|2  (0=idle, 1=running, 2=finished)
        static void ConPfPaste(IConsole::IResult *pResult, void *pUserData);       // kx_pf_paste

	// Placeholder processing for kx_send and UI Send Command
	static std::string ReplacePlaceholders(const std::string &Cmd, int DummyIndex, CGameClient *pGame);

	void SmartDummySwitch();

        // v6.7: Smart Copy Moves — rebuild the per-dummy allow list (top-N by
        // sort metric among the filter-passing dummies). Public: called from
        // controls.cpp (Always mode) and from OnUpdate (Trigger capture).
        void SmartCopyRecompute();
        // v6.7: shared dummy filter check (ESP filter semantics without the
        // Dummy filter) — used by Smart Copy Moves and Smart Dummy Switch.
        bool DummyPassesFilters(int Dummy, int teamFilter, int ddraceTeamFilter, int ddraceTeamId,
                int friendFilter, int clanmateFilter, int targetsFilterMode, const char *pTargetsIds,
                int freezeFilter) const;
        // v6.7: clear the Without Repeat visited list (round restart).
        void SdsResetVisited();

        // v6.17: kx_send as a callable — execute pCmd on the dummies listed in
        // pIds ("-1" = all, otherwise a comma list). Placeholders are replaced
        // per dummy; m_ClDummy is switched for the duration. Public: the
        // ClickGUI "Send Command (Beta)" button passes the ids of the dummies
        // whose Send toggle is enabled.
        void SendToDummies(const char *pIds, const char *pCmd);

private:
        std::mutex m_PfInfoMutex;
        std::array<TPfPreviewFrames, 2> m_aPfPreviewFrames{};
        std::array<SPfUiStats, 2> m_aPfInfoStats{};
        std::array<double, 2> m_aPfInfoStartedAt{};
        uint64_t m_PfInfoRunSerial = 0;
        uint64_t m_PfInfoRunId = 0; // main-thread start; copied into the worker context
        uint64_t PfInfoBegin(bool RealTime);
        void PfInfoClear(bool RealTime);
        void PfInfoResetTab();
        void PfInfoPublish(bool RealTime, const SPfUiStats &Stats);
        void PfInfoFinish(bool RealTime, uint64_t RunId, uint64_t RetainedBytes, bool ValidRoute = true);
        uint64_t PfInfoRetainedBytes(bool RealTime);
        static uint64_t PfInfoResultBytes(const PfChunkResult &Result);

        // =========================================================
        // Internal helpers (v1.56.32 refactor — extracted from ProcessDummy
        // and the two Compute*Pathfinder methods to kill duplication and
        // make the per-dummy tick readable.  Behavior is identical.)
        // =========================================================

        // Zero direction/jump/hook, advance the fire-release bit, mask fire,
        // and copy back into m_Controls.  Used by every early-return path.
        void ResetAndCommitInput(CGameClient *pGame, CNetObj_PlayerInput *pInput, int Dummy);

        // Issue a "kill" console command on the given dummy by temporarily
        // switching g_Config.m_ClDummy.  No-op safe (restores prior value).
        void IssueKillForDummy(int Dummy);

        // Detect map dimension change / 5-second reload timer.  Two slots so
        // PathfinderGo + Attack-BranchA share one timer (legacy behaviour)
        // while Attack-BranchB keeps its own independent timer.
        //   reloadSlot 0 = shared (PathfinderGo + Attack-BranchA)
        //   reloadSlot 1 = separate (Attack-BranchB / smart-rescue)
        // Returns true when LoadMapGrid() was called.
        bool MaybeReloadMapGrid(int reloadSlot);

        // --- ProcessDummy sub-steps (each returns true when it handled the
        //     tick and ProcessDummy should return immediately; false = fall
        //     through to the next stage). ---
        bool HandleFrozenDummy(CGameClient *pGame, CNetObj_PlayerInput *pInput, int Dummy, int LocalID);
        bool HandleNoFeatureIdle(CGameClient *pGame, CNetObj_PlayerInput *pInput, int Dummy, CBotNetDummy &State);
        bool ProcessMacroPlayback(CGameClient *pGame, CNetObj_PlayerInput *pInput, int Dummy, CBotNetDummy &State);
        bool ProcessMacroRecording(CGameClient *pGame, CNetObj_PlayerInput *pInput, int Dummy, CBotNetDummy &State, int LocalID, int64_t CurTick);
        bool ApplyClientDelayGate(CGameClient *pGame, CNetObj_PlayerInput *pInput, int Dummy);
        bool ProcessCopyMoves(CGameClient *pGame, CNetObj_PlayerInput *pInput, int Dummy);
        bool ProcessPathfinderGo(CGameClient *pGame, CNetObj_PlayerInput *pInput, int Dummy, CBotNetDummy &State, int LocalID);

};

#endif
