#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>
#include <game/client/components/kinetix/attack/helpers.h>
#include <game/client/components/kinetix/rt_pathfinder/rt_pathfinder_simulation.h>
#include <game/client/components/chat.h>

#include <engine/http.h>

#include <cmath>
#include <memory>

// =========================================================
// CONSTRUCTOR / DESTRUCTOR
// =========================================================

CBotNet::CBotNet()
{
        // v1.56.171 BUG9: all kx_ on/off + numeric settings are now MACRO_CONFIG_INT
        // cvars (defaults in config_variables.h). Constructor no longer initializes them.
        for(int i = 0; i < 128; i++)
        {
                m_TargetList[i] = false;
                m_BotsList[i] = false;
                m_RescueList[i] = false;
        }

        // String buffers for UI input fields
        m_aTargetIDsStr[0] = '\0';
        m_aBotsIDsStr[0] = '\0';
        m_aRescueIDsStr[0] = '\0';
        // "Dummy IDs" default: every dummy slot is a helper.
        m_aHelpersDummyIDsStr[0] = '\0';
        SyncStrToDummyIDs(m_aHelpersDummyIDsStr, m_HelpersDummyList);

        // Pathfinder tab (Kinetix→Pathfinder) — chunk-based mini TAS maker.
        m_PfState = PF_STATE_IDLE;
        m_PfChunkCount = 0;
        m_PfStartPos = vec2(0, 0);
        m_PfCurPos = vec2(0, 0);
        m_PfCurVel = vec2(0, 0);
        m_PfCurHookState = 0;       // HOOK_IDLE
        m_PfCurHookPos = vec2(0, 0);
        m_PfCurHookDir = vec2(0, 0);
        m_PfCurHookTick = 0;
        m_PfCurFreezeTime = 0;
        m_PfCurJumped = 0;
        m_PfTickCounter = 0;
        m_PfFlowField = nullptr;
        m_PfTotalFreezeTicks = 0;
        m_PfBacktrackIdx = 0;

        // State-Lattice A* state
        PfNodeStoreReset();
        m_PfSearch.m_Open.clear();
        m_PfSearch.m_BeamReserve.clear();
        m_PfSearch.m_OpenBackup.clear();
        m_PfSearch.m_BestG.Clear();
        m_PfSearch.m_GreedyG.Clear();
        m_PfSearch.m_Greedy = false;
        m_PfSearch.m_GreedyTried = false;
        m_PfAGoalIdx = -1;
        m_PfAStarted = false;
        m_PfAPathReady = false;
        m_PfAExpandCount = 0;
        m_PfFullInputs.clear();
        m_pPfRaceTracks.reset();
        m_PfFullInputsIdx = 0;

        m_MapWidth = 0;
        m_MapHeight = 0;
        m_pMapGrid = nullptr;
        m_pFrontGrid = nullptr;
        m_MapGridLoaded = false;
        m_pfDist = nullptr;
        m_pfFreezeDist = nullptr;
        m_aLastMapName[0] = '\0';
        m_PfEditorMode = 0;
        m_pForbiddenGrid = nullptr;
        m_pCustomFinishGrid = nullptr;

        // Real-Time Pathfinder
        m_RtPfState = 0;
        m_RtPfEditorMode = 0;
        m_RtPfLocalID = -1;
        m_RtPfPlayIdx = 0;
        m_RtPfLastProcessedTick = -1;
        m_RtPfPrevHookState = 0;
        m_RtPfFlowField = nullptr;
        m_pRtForbiddenGrid = nullptr;
        m_pRtCustomFinishGrid = nullptr;
        m_RtPfRebuildFreeze = 0;

        // v6.7: Smart Copy Moves / Smart Dummy Switch runtime state.
        for(int D = 0; D < MAX_DUMMIES; D++)
        {
                m_aSmartCopyAllow[D] = false;
                m_aSdsVisited[D] = -1;
                m_aDummyActiveSeq[D] = -1;
        }
        m_SdsVisitedCount = 0;
        m_ActiveSeqCounter = 0;
        m_PrevActiveSeqDummy = -1;
        m_PrevClDummyCopyMoves = -1;
        m_PrevKxSmartCopyMoves = 0;

        // Per-dummy state is auto-initialized by CBotNetDummy constructor
}

CBotNet::~CBotNet()
{
	if(m_pHelpersController)
		m_pHelpersController->Stop();
	PfThreadStop();
	if(m_PfBaseWorld) { delete m_PfBaseWorld; m_PfBaseWorld = nullptr; }
	if(m_pMapGrid) delete[] m_pMapGrid;
        if(m_pFrontGrid) delete[] m_pFrontGrid;
	if(m_pfDist) delete[] m_pfDist;
	if(m_pfFreezeDist) delete[] m_pfFreezeDist;
	if(m_PfFlowField) delete[] m_PfFlowField;
	if(m_PfScoreField) delete[] m_PfScoreField;
	if(m_pForbiddenGrid) delete[] m_pForbiddenGrid;
	if(m_pCustomFinishGrid) delete[] m_pCustomFinishGrid;

	// Real-Time Pathfinder: join the worker + free all RT-owned buffers
	RtPfStop();
	if(m_RtPfFlowField) { delete[] m_RtPfFlowField; m_RtPfFlowField = nullptr; }
	if(m_pRtForbiddenGrid) { delete[] m_pRtForbiddenGrid; m_pRtForbiddenGrid = nullptr; }
	if(m_pRtCustomFinishGrid) { delete[] m_pRtCustomFinishGrid; m_pRtCustomFinishGrid = nullptr; }
}

bool CBotNet::OnInput(const IInput::CEvent &Event)
{
	if(m_PfEditorMode == 0 && m_RtPfEditorMode == 0)
		return false;
	if(g_Config.m_ClClickGui != 0)
		return false;
	CGameClient *pGame = GameClient();
	if(!pGame || pGame->m_Menus.IsActive())
		return false;
	if(Event.m_Key != KEY_MOUSE_1 && Event.m_Key != KEY_MOUSE_2)
		return false;
	return (Event.m_Flags & (IInput::FLAG_PRESS | IInput::FLAG_RELEASE)) != 0;
}

static void ConDummySwitch(IConsole::IResult *pResult, void *pUserData)
{
        ((CBotNet *)pUserData)->SmartDummySwitch();
}

void CBotNet::SmartDummySwitch()
{
	if(!g_Config.m_KxSdsEnabled)
		return;
	if(GameClient()->m_Tas.IsJoined())
	{
		if(!GameClient()->m_Tas.PgDummyFunctions())
			return;
		// TAS dummy slots are local characters, not network connections. Switch
		// the sandbox slot directly instead of changing cl_dummy (which remains
		// pinned to connection 0 while the playground owns input).
		const int Cur = GameClient()->m_Tas.PgActiveDummy();
		for(int Offset = 1; Offset < GameClient()->m_Tas.PgDummyLimit(); ++Offset)
		{
			const int Next = (Cur + Offset) % GameClient()->m_Tas.PgDummyLimit();
			if(Next == 0 || GameClient()->m_Tas.PgDummyConnected(Next))
			{
				GameClient()->m_Tas.SetPgActiveDummy(Next);
				return;
			}
		}
		return;
	}
	if(GameClient()->m_Tas.IsRealPlaying())
		return;

        const int Cur = g_Config.m_ClDummy;
        const int Order = g_Config.m_KxSdsOrder;

        CGameClient *pGame = GameClient();
        const int activeId = pGame->m_aLocalIds[Cur];

        // Reference points for the Nearest To Me / Nearest To Aim orders: the
        // active player's predicted position and the world point under the
        // crosshair. v6.7: zoom-accurate — same conversion as the spawner
        // cursor (tas.cpp SpawnerTargetPos): m_aTargetPos is stored in unzoomed
        // camera space, so the world point is cam + (target - cam) * zoom.
        vec2 ActivePos(0.0f, 0.0f);
        vec2 AimPoint(0.0f, 0.0f);
        const bool haveRef = activeId >= 0 && activeId < 128 && pGame->m_aClients[activeId].m_Active;
        if(haveRef)
        {
                ActivePos = pGame->m_aClients[activeId].m_Predicted.m_Pos;
                const CNetObj_PlayerInput &In = pGame->m_Controls.m_aInputData[Cur];
                const vec2 Cam = pGame->m_Camera.m_Center;
                const float Zoom = pGame->m_Camera.m_Zoom;
                if(Zoom > 0.001f)
                        AimPoint = Cam + (pGame->m_Controls.m_aTargetPos[Cur] - Cam) * Zoom;
                else
                        AimPoint = ActivePos + vec2((float)In.m_TargetX, (float)In.m_TargetY);
        }

        // Candidates: main slot or any connected dummy except the current one,
        // passing the SDS filters. Key: 0=slot id, 1/2=distance² to me/aim,
        // 3=last-active recency (most recent first, never-active last).
        int aCand[MAX_DUMMIES];
        long long aKey[MAX_DUMMIES];
        int NumCand = 0;
        for(int D = 0; D < MAX_DUMMIES; D++)
        {
                if(D == Cur)
                        continue;
                if(!(D == 0 || Client()->DummyConnected(D)))
                        continue;

                long long Key = (long long)D;
                const int Cid = pGame->m_aLocalIds[D];
                // Position of the candidate dummy. The active snapshot only holds
                // a character while it is inside the active tee's view
                // (CCharacter::IsSnappingCharacterInView), but every connection
                // always receives its own character (the server never clips the
                // snapping client), so an off-screen dummy is read from its own
                // connection's snapshot.
                bool HavePos = false;
                vec2 DummyPos(0.0f, 0.0f);
                if(Cid >= 0 && Cid < 128)
                {
                        if(pGame->m_Snap.m_aCharacters[Cid].m_Active)
                        {
                                DummyPos = pGame->m_aClients[Cid].m_Predicted.m_Pos;
                                HavePos = true;
                        }
                        else
                        {
                                const CNetObj_Character *pChar = (const CNetObj_Character *)Client()->SnapFindItemConn(
                                        D, IClient::SNAP_CURRENT, NETOBJTYPE_CHARACTER, Cid);
                                if(pChar)
                                {
                                        DummyPos = vec2((float)pChar->m_X, (float)pChar->m_Y);
                                        HavePos = true;
                                }
                        }
                }
                if(Order == 3)
                {
                        // Last Active: recency is tracked client-side, so it also
                        // works for unloaded dummies.
                        Key = -(long long)(m_aDummyActiveSeq[D] + 1);
                }
                else if(Order != 0)
                {
                        if(haveRef && HavePos)
                        {
                                if(Order == 1)
                                {
                                        const vec2 d = DummyPos - ActivePos;
                                        Key = (long long)(d.x * d.x + d.y * d.y);
                                }
                                else // Nearest To Aim
                                {
                                        const vec2 d = DummyPos - AimPoint;
                                        Key = (long long)(d.x * d.x + d.y * d.y);
                                }
                        }
                        else
                        {
                                // No character at all (dead / not spawned yet):
                                // keep it after every positioned candidate.
                                Key = 0x4000000000000000LL;
                        }
                }

                if(!DummyPassesFilters(D, g_Config.m_KxSdsTeam, g_Config.m_KxSdsDdraceTeam, g_Config.m_KxSdsDdraceTeamId,
                        g_Config.m_KxSdsFriend, g_Config.m_KxSdsClanmate, g_Config.m_KxSdsTargetsMode,
                        g_Config.m_KxSdsTargets, g_Config.m_KxSdsFreeze))
                        continue;

                aCand[NumCand] = D;
                aKey[NumCand] = Key;
                NumCand++;
        }

        // Insertion sort by (key, slot id) — tiny lists, no <algorithm>.
        for(int i = 1; i < NumCand; i++)
        {
                const int CD = aCand[i];
                const long long CK = aKey[i];
                int j = i;
                while(j > 0 && (aKey[j - 1] > CK || (aKey[j - 1] == CK && aCand[j - 1] > CD)))
                {
                        aKey[j] = aKey[j - 1];
                        aCand[j] = aCand[j - 1];
                        j--;
                }
                aKey[j] = CK;
                aCand[j] = CD;
        }

        int Next = -1;
        const bool noRepeat = Order != 0 && g_Config.m_KxSdsNoRepeat != 0;
        if(noRepeat)
        {
                // The round memory holds where we have BEEN: the slot we are
                // leaving joins it now (the destination joins when we leave it
                // later). Skip every visited slot; when all candidates were
                // visited, clear the memory and start a new round.
                bool HaveCur = false;
                for(int v = 0; v < m_SdsVisitedCount; v++)
                {
                        if(m_aSdsVisited[v] == Cur)
                        {
                                HaveCur = true;
                                break;
                        }
                }
                if(!HaveCur && m_SdsVisitedCount < MAX_DUMMIES)
                        m_aSdsVisited[m_SdsVisitedCount++] = Cur;

                for(int i = 0; i < NumCand && Next < 0; i++)
                {
                        bool Visited = false;
                        for(int v = 0; v < m_SdsVisitedCount; v++)
                        {
                                if(m_aSdsVisited[v] == aCand[i])
                                {
                                        Visited = true;
                                        break;
                                }
                        }
                        if(!Visited)
                                Next = aCand[i];
                }
                if(Next < 0 && NumCand > 0)
                {
                        m_SdsVisitedCount = 0;
                        Next = aCand[0];
                }
        }
        else if(NumCand > 0)
                Next = aCand[0];

        if(Next >= 0 && Next != Cur)
                g_Config.m_ClDummy = Next;
}

// =========================================================
// ON CONSOLE INIT
// =========================================================

void CBotNet::OnConsoleInit()
{
        // v1.56.171 BUG9: most kx_ commands converted to MACRO_CONFIG_INT cvars.
        // Only complex/temporal commands remain registered here. The cvar-converted
        // commands (kx_helpers, kx_aimbot, kx_autoaim, etc.) are now accessible via
        // `toggle kx_helpers 1 0` in binds and via direct `kx_helpers 1` in console.
        Console()->Register("kx_targets", "s[ids]", CFGFLAG_CLIENT, ConSetTargets, this, "Targets");
        Console()->Register("kx_bots", "s[ids]", CFGFLAG_CLIENT, ConSetBots, this, "Bots (allies)");
        Console()->Register("kx_atk_dists", "fffffff", CFGFLAG_CLIENT, ConAttackDists, this, "Radii (fire, hook, rescue, target, main, stand, main stand)"); // v1.56.258: kx_atk_set removed
        Console()->Register("kx_rescue_ids", "s[ids]", CFGFLAG_CLIENT, ConRescueIds, this, "Rescue/Unrescue IDs");
        Console()->Register("kx_pathfinder_go", "i[on] ?i[x] ?i[y]", CFGFLAG_CLIENT, ConPathfinderGo, this, "Move to position: 0=disable, 1 x y=enable and set target");
        Console()->Register("kx_macro_load", "s[path]", CFGFLAG_CLIENT, ConMacroLoad, this, "Load macro from file");
        Console()->Register("kx_macro_play", "i[on]", CFGFLAG_CLIENT, ConMacroPlay, this, "Play loaded macro (1=start, 0=stop)");
        Console()->Register("kx_macro_record", "i[on]", CFGFLAG_CLIENT, ConMacroRecord, this, "Record macro (1=start, 0=stop)");
        Console()->Register("kx_macro_save", "s[path]", CFGFLAG_CLIENT, ConMacroSave, this, "Save recorded macro to file");
        Console()->Register("kx_macro_capture", "i[id]", CFGFLAG_CLIENT, ConMacroCapture, this, "Set capture ID for macro recording");
        Console()->Register("kx_send", "s[dummyids] r[command]", CFGFLAG_CLIENT, ConSendDummy, this, "Execute command on dummies (-1=all, 0,1,2=specific)");

        // Pathfinder tab (Kinetix→Pathfinder) — chunk-based mini TAS maker
        Console()->Register("kx_pf_live", "i[state]", CFGFLAG_CLIENT, ConPfLive, this, "Pathfinder tab: 0=idle, 1=running, 2=finished");
	Console()->Register("kx_pf_paste", "", CFGFLAG_CLIENT, ConPfPaste, this, "Pathfinder: paste the found path into TAS Playground as the current run");
	Console()->Register("kx_dummy_switch", "", CFGFLAG_CLIENT, ConDummySwitch, this, "Switch to next dummy (smart dummy switch)");

	// v6.5: central Kinetix data folder in the save directory (on Android this
	// is the app's external files dir, i.e. Android/data/<pkg>/files/Kinetix).
	// Created on startup together with its subfolders, so users can drop TAS
	// files or scripts in before the client ever wrote anything there.
	Storage()->CreateFolder("Kinetix", IStorage::TYPE_SAVE);
	Storage()->CreateFolder("Kinetix/TAS", IStorage::TYPE_SAVE);
	Storage()->CreateFolder("Kinetix/Scripts", IStorage::TYPE_SAVE);

	// Kinetix Dummy Manager (v1.56.282): register the dummy%d_* / kx_dummy_limit
	// runtime commands, load Kinetix/dummy_settings.cfg (migrating the old
	// kinetix_dummies.cfg on first run) and push the per-slot proxies + limit
	// into the engine.
	m_Dummy.Init(Console(), Client(), Storage());
}

// =========================================================
// ENGINE LIFECYCLE (CComponent virtuals)
// =========================================================

// OnReset: called by CGameClient::OnConnected() right after OnMapLoad()
// (gameclient.cpp:810-811), and on full client reset. Disables all active
// botnet modes and resets every dummy's state machine + input buffer.
void CBotNet::OnReset()
{
        if(m_pHelpersController)
        {
                m_pHelpersController->Stop();
                m_pHelpersController.reset();
        }
        if(m_RtPfState != 0)
                RtPfStop();
        // v1.56.260: feature toggles (Helpers/CopyMoves) are no longer zeroed
        // here — they persist across server changes until the user disables
        // them (Random Aim removed entirely).
        for(int D = 0; D < MAX_DUMMIES; D++)
        {
                m_aDummies[D].Reset();
                ResetDummyInputs(D);
                // v6.7: Smart Copy Moves / Smart Dummy Switch runtime state.
                m_aSmartCopyAllow[D] = false;
                m_aSdsVisited[D] = -1;
                m_aDummyActiveSeq[D] = -1;
        }
        m_SdsVisitedCount = 0;
        m_ActiveSeqCounter = 0;
        m_PrevActiveSeqDummy = -1;
        m_PrevClDummyCopyMoves = -1;
        m_PrevKxSmartCopyMoves = 0;
}

// OnMapLoad (v1.56.164): called by CGameClient::OnConnected() after
// m_Layers.Init() + m_Collision.Init() on EVERY map load (map vote,
// reconnect, demo start). The engine has already swapped in the new map —
// our cached pathfinder map data (grid, flow field, BFS score field,
// finish tiles, A* search state, trajectory) is now stale and must be
// invalidated.
//
// Previously pathfinder only reloaded the grid via MaybeReloadMapGrid()
// (called from dummies/attack) which compared GameLayer W/H. That misses:
//   - same-size map swaps (vote to a different map with identical W*H)
//   - PathfinderGo/Attack branches that don't call MaybeReloadMapGrid
// And even when LoadMapGrid() DID run, it left m_PfFlowField alive
// (fixed in LoadMapGrid itself — see map_grid.cpp).
//
// Here we just flag the grid as unloaded; the next UpdatePathfinder() /
// MaybeReloadMapGrid() / PfResetRun() call will lazy-reload via the
// existing `if(!m_MapGridLoaded) LoadMapGrid();` guards. We also stop
// any in-flight search (its nodes reference old tile coords) and clear
// playback so kx_pf_paste can't replay a stale path.
void CBotNet::OnMapLoad()
{
        if(m_pHelpersController)
        {
                m_pHelpersController->Stop();
                m_pHelpersController.reset();
        }
        // Force lazy grid reload on next access. LoadMapGrid() frees the old
        // buffers (including m_PfFlowField/m_PfScoreField — see map_grid.cpp)
        // and re-reads tile data from the freshly-loaded IMap.
        m_MapGridLoaded = false;

        // Abort any in-flight A* search — its nodes reference old tile coords.
        // PfClearSearchState (v1.56.165) releases all A*/RHEA buffers +
        // playback state in one shot (also fixes BUG4 — heavy buffers were
        // previously left alive across the idle period, leading to crash on
        // restart when their vector headers got corrupted by sibling OOB writes).
        m_PfState = PF_STATE_IDLE;
        PfClearSearchState();
        m_PfVPath.clear();

        m_TripleFlyHooking = false;
        m_TripleFlyWasActive = false;
        m_TripleFlyDummy = -1;

        // RT Pathfinder: abort the run, drop the editor grids + field
        // (the map changed — all RT tile references are stale).
        m_RtPfState = 0;
        m_RtPfEditorMode = 0;
        RtPfStop();
        if(m_RtPfFlowField) { delete[] m_RtPfFlowField; m_RtPfFlowField = nullptr; }
        if(m_pRtForbiddenGrid) { delete[] m_pRtForbiddenGrid; m_pRtForbiddenGrid = nullptr; }
        if(m_pRtCustomFinishGrid) { delete[] m_pRtCustomFinishGrid; m_pRtCustomFinishGrid = nullptr; }
        m_RtPfForbiddenTiles.clear();
        m_RtPfCustomFinishTiles.clear();
        m_RtPfFinishTiles.clear();

        CGameClient *pGame = GameClient();
        if(pGame)
        {
                for(int D = 0; D < MAX_DUMMIES; D++)
                {
                        pGame->m_aDummyFire[D] = 0;
                        pGame->m_aDummyLastFireTick[D] = 0;
                        pGame->m_aHammerSession[D] = false;
                        pGame->m_aHammerSessionHit[D] = false;
                        pGame->m_aHammerSessionAim[D] = vec2(0.0f, 0.0f);
                        pGame->m_aHammerPipelineAim[D] = vec2(0.0f, 0.0f);
                        pGame->m_aHammerPipelineOwnsAim[D] = false;
                }
        }

        // m_PfFlowField / m_PfScoreField / m_PfFinishTiles are freed inside
        // LoadMapGrid() on next call; no need to touch them here (and doing
        // so would risk a double-free if LoadMapGrid hasn't run yet).
}

void CBotNet::OnUpdate()
{
        if(Client()->State() != IClient::STATE_ONLINE && Client()->State() != IClient::STATE_DEMOPLAYBACK)
        {
                if(m_pHelpersController)
                {
                        m_pHelpersController->Stop();
                        m_pHelpersController.reset();
                }
                return;
        }

        // v6.7: last-active dummy sequence — stamp the slot that just became
        // the active dummy ("Last Active" sorting for Smart Copy Moves / SDS).
        if(g_Config.m_ClDummy != m_PrevActiveSeqDummy)
        {
                m_aDummyActiveSeq[g_Config.m_ClDummy] = ++m_ActiveSeqCounter;
                m_PrevActiveSeqDummy = g_Config.m_ClDummy;
        }

        // v1.56.171 BUG9: cvar change-detection. Since kx_ commands are now cvars,
        // there's no Con-handler to run side effects. We poll the cvar each tick
        // and run the side effects (ResetDummyInputs, HelpersPlan.Reset, etc.) when
        // a value transitions. This replaces the old ConStand/ConAutoAim/... handlers.
        #define KX_CVAR_FALL(prev, cvar) do { \
                int cur = g_Config.cvar; \
                if(prev != cur) { \
                        if(prev && !cur) { for(int D = 0; D < MAX_DUMMIES; D++) ResetDummyInputs(D); } \
                        prev = cur; \
                } } while(0)
        KX_CVAR_FALL(m_PrevKxHelpers, m_KxHelpers);
        KX_CVAR_FALL(m_PrevKxRescue, m_KxRescue);
        KX_CVAR_FALL(m_PrevKxCopyMoves, m_KxCopyMoves);
        // v1.56.258: legacy attack toggles (Stand/AutoAim/AutoFire/AutoHook/Move/
        // KillFrz/AtkMain/Hammer/SmartDetect/SmartRescue/AvoidFreeze/PfHook/
        // Kinodynamic/AtkPathfinder/PfSimulatePlayers/AtkHookDelay) removed.
        #undef KX_CVAR_FALL

        // Pathfinder tab: run one chunk per update if RUNNING.  Placed before the
        // dummy loop so it never interferes with the active dummy's inputs (the
        // tab only simulates + renders; it does NOT write inputs to any dummy).
        UpdatePathfinder();

        // Laser unfreeze: predict freeze and auto-fire laser to unfreeze self.
        // Runs on the active player's input (not dummies).
        // While TAS stages real dummies, its tab-Pathfinder route inputs own the
        // dummies; helpers / copy-moves must not rebase the same counters.
        const bool TasOwnsInput = GameClient()->m_Tas.IsJoined() || GameClient()->m_Tas.IsRealPlaying() ||
                GameClient()->m_Tas.IsPreparing();
        if(!TasOwnsInput)
                UpdateLaserUnfreeze();

        if(!TasOwnsInput)
                UpdateFunctions();

        // v1.56.151: Fly Ride — pilot hooks/hammers nearest dummy, WASD moves anchor.
        if(!TasOwnsInput)
        {
                UpdateFlyRide();
                UpdateTripleFly();
        }

        // v1.56.262: Admin Alarm — alert in chat when an RCON admin is present.
        UpdateAdminAlarm();

        UpdatePfTileEditor();

        // RT Pathfinder: separate tile editor + per-tick playback bookkeeping
        UpdateRtPfTileEditor();
        UpdateRtPathfinder();

        CGameClient *pGame = GameClient();
        if(!pGame->m_Snap.m_pLocalInfo)
        {
                UpdateHelpersController();
                return;
        }

        // v6.7: Smart Copy Moves Trigger — capture the top-N allow list exactly
        // when copy moves (or the smart gate itself) turns ON while copy moves
        // is active. Later top changes do NOT re-capture until re-enable.
        const bool copyOn = g_Config.m_ClDummyCopyMoves != 0;
        const bool smartOn = g_Config.m_KxSmartCopyMoves != 0;
        if(smartOn && copyOn && g_Config.m_KxSmartCopyApply == 0 &&
                (!m_PrevClDummyCopyMoves || !m_PrevKxSmartCopyMoves))
                SmartCopyRecompute();
        m_PrevClDummyCopyMoves = copyOn ? 1 : 0;
        m_PrevKxSmartCopyMoves = smartOn ? 1 : 0;

        // Main and the configured lists define allies. Local connections remain
        // eligible attack targets unless the user excludes them.
        // v1.56.259: parse the UI ID strings into the bool lists.  SyncStrToIDs
        // existed but was never called anywhere — 'Target IDs'/'Rescue IDs'
        // never reached the selection loops, so explicit targets did nothing.
        SyncStrToIDs(m_aTargetIDsStr, m_TargetList);
        SyncStrToIDs(m_aRescueIDsStr, m_RescueList);
        SyncStrToDummyIDs(m_aHelpersDummyIDsStr, m_HelpersDummyList);

        // Auto main: automatically set main ID to the currently active dummy
        if(g_Config.m_KxAutoMain && g_Config.m_KxHelpers)
        {
                int ActiveID = pGame->m_aLocalIds[g_Config.m_ClDummy];
                if(ActiveID >= 0 && g_Config.m_KxMain != ActiveID)
                        g_Config.m_KxMain = ActiveID;
        }

        UpdateHelpersController();

        // ── DDNet-compatibility gate ──────────────────────────────────────────
        // DDNet has NO ProcessDummy. Its dummy input pipeline is:
        //   1. controls.cpp SnapInput  (copy_moves / dummy_control for inactive D)
        //   2. gameclient.cpp OnSnapInput  (hammer branch for inactive D)
        //   3. gameclient.cpp OnDummySwap  (fire counter transfer on cl_dummy swap)
        //
        // Kinetix adds ProcessDummy for its OWN botnet features (attack, copy mirror,
        // pathfinder, macro, random aim). When NONE of these are active, running
        // ProcessDummy only causes damage: HandleNoFeatureIdle → ResetAndCommitInput
        // clobbers m_aDummyInput[D].m_Direction/Jump/Hook every frame, which breaks
        // the OnSnapInput skip-release check and delays hammer release sends.
        //
        // Solution: skip the entire ProcessDummy loop when no botnet features are
        // active. This makes the default dummy input pipeline byte-identical to DDNet.
        // The sandbox and a real replay own every input: network dummy bots
        // (helpers, copy mirror, aled, macros, pathfinder go) must not run.
        if(TasOwnsInput)
                return;
        bool anyBotnetFeature = g_Config.m_KxHelpers || g_Config.m_KxCopyMoves || g_Config.m_KxAledEnabled;
        if(!anyBotnetFeature)
        {
                for(int D = 0; D < MAX_DUMMIES; D++)
                {
                        if(D == g_Config.m_ClDummy)
                                continue;
                        if(D != 0 && !Client()->DummyConnected(D))
                                continue;
                        if(m_aDummies[D].m_MacroPlaying || m_aDummies[D].m_PathfinderGoActive)
                        {
                                anyBotnetFeature = true;
                                break;
                        }
                }
        }
        if(!anyBotnetFeature)
                return;

        for(int D = 0; D < MAX_DUMMIES; D++)
        {
                if(D == g_Config.m_ClDummy)
                {
                        m_aDummies[D].m_AledOwnsInput = false;
                        continue;
                }
                if(D != 0 && !Client()->DummyConnected(D))
                {
                        m_aDummies[D].m_AledOwnsInput = false;
                        continue;
                }
                int LocalID = pGame->m_aLocalIds[D];
                if(LocalID < 0 || LocalID >= MAX_CLIENTS)
                {
                        m_aDummies[D].m_AledOwnsInput = false;
                        continue;
                }
                if(!pGame->m_aClients[LocalID].m_Active)
                {
                        m_aDummies[D].m_AledOwnsInput = false;
                        continue;
                }
                ProcessDummy(D);
        }
}

void CBotNet::OnShutdown()
{
        if(m_pHelpersController)
        {
                m_pHelpersController->Stop();
                m_pHelpersController.reset();
        }
}

void CBotNet::UpdateHelpersController()
{
        if(!m_pHelpersController && g_Config.m_KxHelpers)
                m_pHelpersController = std::make_unique<CHelpersController>();
        if(m_pHelpersController)
                m_pHelpersController->Update(*this, *GameClient());
}

void CBotNet::OnHelpersPrediction()
{
        UpdateHelpersController();
        if(m_pHelpersController)
                m_pHelpersController->OnPrediction(*this, *GameClient());
}

bool CBotNet::ApplyHelpersInput(int Dummy, CNetObj_PlayerInput *pInput)
{
        if(!pInput || !m_pHelpersController)
                return false;
        return m_pHelpersController->ApplyInput(*this, *GameClient(), Dummy, *pInput);
}

// =========================================================
// PROCESS DUMMY — core logic for one inactive dummy
// =========================================================

// =========================================================
// PROCESSDUMMY SUB-STEPS (v1.56.32 refactor)
// Each handler corresponds to one early-return block that used to live
// inline in ProcessDummy.  Returns true when it handled the tick (and
// ProcessDummy must return immediately); false = fall through to the
// next stage.  Logic is identical to the inlined originals.
// =========================================================

void CBotNet::OnRender()
{
        // Pathfinder tab: render the accumulated trajectory whenever the state
        // machine has produced a path (RUNNING or FINISHED).
        RenderPfTileEditor();

        if(m_PfState != PF_STATE_IDLE)
                RenderPathfinderPath();

        // RT Pathfinder: separate editor overlay + path rendering
        RenderRtPfTileEditor();
        if(m_RtPfState != 0)
                RenderRtPathfinderPath();

        // Laser unfreeze: render successful laser path (Show attempt)
        RenderLaserUnfreezePath();

        // v1.56.159: Fly Ride — render red tile at anchor (debug visual).
        RenderFlyRideAnchor();

}

// =========================================================
// v1.56.263: Admin Alarm (Visuals) — per-level, like AimBot per-weapon.
// Watches every player's auth level (the same m_AuthLevel the scoreboard
// uses for the authed-name color); each level (helper / moderator / admin)
// has its own Message / Repeat / Every ms config. The alarm shows a LOCAL
// chat echo — nothing is ever sent to the server — with {n} replaced by
// the admin's nickname. Without Repeat it fires only on the join
// transition; with Repeat it keeps echoing every level's interval while
// such an admin is online.
// =========================================================

// Appends Src into Dst replacing every "{n}" with pNick.
static void AdminAlarmBuildMsg(char *pDst, int DstSize, const char *pSrc, const char *pNick)
{
        int w = 0;
        for(int r = 0; pSrc[r] && w < DstSize - 1;)
        {
                if(pSrc[r] == '{' && pSrc[r + 1] == 'n' && pSrc[r + 2] == '}')
                {
                        for(const char *p = pNick; *p && w < DstSize - 1; p++)
                                pDst[w++] = *p;
                        r += 3;
                }
                else
                {
                        pDst[w++] = pSrc[r++];
                }
        }
        pDst[w] = '\0';
}

void CBotNet::UpdateAdminAlarm()
{
        CGameClient *pGame = GameClient();
        if(!pGame || Client()->State() != IClient::STATE_ONLINE)
                return;

        // Track the authed set every frame (even while the master toggle is
        // off) so enabling the feature doesn't treat already-present admins
        // as freshly joined.
        static bool s_aWasAuthed[MAX_CLIENTS] = {};
        static int s_aLastAlarmTick[3] = {-1000000, -1000000, -1000000};

        bool aAnyAdmin[3] = {false, false, false};
        bool aNewAdmin[3] = {false, false, false};
        int aAdminId[3] = {-1, -1, -1};
        int aNewAdminId[3] = {-1, -1, -1};
        for(int i = 0; i < MAX_CLIENTS; i++)
        {
                const int L = pGame->m_aClients[i].m_Active ? pGame->m_aClients[i].m_AuthLevel : 0;
                if(L >= 1)
                {
                        const int Idx = std::min(L, 3) - 1; // helper(1)→0, mod(2)→1, admin(3+)→2
                        aAnyAdmin[Idx] = true;
                        if(aAdminId[Idx] < 0)
                                aAdminId[Idx] = i;
                        if(!s_aWasAuthed[i])
                        {
                                aNewAdmin[Idx] = true;
                                if(aNewAdminId[Idx] < 0)
                                        aNewAdminId[Idx] = i;
                        }
                }
                s_aWasAuthed[i] = L >= 1;
        }

        if(!g_Config.m_KxAdminAlarm)
                return;

        const int CurTick = Client()->GameTick(g_Config.m_ClDummy);
        for(int L = 0; L < 3; L++)
        {
                const char *pMsg = (L == 0) ? g_Config.m_KxAdminAlarmMsg1 :
                        (L == 1) ? g_Config.m_KxAdminAlarmMsg2 : g_Config.m_KxAdminAlarmMsg3;
                const int Repeat = (L == 0) ? g_Config.m_KxAdminAlarmRep1 :
                        (L == 1) ? g_Config.m_KxAdminAlarmRep2 : g_Config.m_KxAdminAlarmRep3;
                const int IntervalMs = (L == 0) ? g_Config.m_KxAdminAlarmMs1 :
                        (L == 1) ? g_Config.m_KxAdminAlarmMs2 : g_Config.m_KxAdminAlarmMs3;

                bool fire = false;
                int who = -1;
                if(aNewAdmin[L])
                {
                        fire = true;
                        who = aNewAdminId[L];
                }
                else if(aAnyAdmin[L] && Repeat)
                {
                        const int IntervalTicks = std::max(1, (IntervalMs * Client()->GameTickSpeed()) / 1000);
                        if(CurTick - s_aLastAlarmTick[L] >= IntervalTicks)
                        {
                                fire = true;
                                who = aAdminId[L];
                        }
                }
                if(!fire || who < 0)
                        continue;

                s_aLastAlarmTick[L] = CurTick;

                // Echo: a LOCAL chat line — nothing is sent to the server.
                // {n} is replaced with the admin's nickname.
                char aMsg[192];
                AdminAlarmBuildMsg(aMsg, sizeof(aMsg), pMsg, pGame->m_aClients[who].m_aName);
                pGame->m_Chat.AddLine(-1, 0, aMsg);
        }
}

// =========================================================
// CONSOLE COMMANDS
// =========================================================

static bool KxFunctionFrozen(CGameClient *pGame, int Id)
{
        if(Id < 0 || Id >= MAX_CLIENTS)
                return false;
        return pGame->m_aClients[Id].m_FreezeEnd != 0 || pGame->m_aClients[Id].m_LiveFrozen;
}

static void KxAimAt(CNetObj_PlayerInput &Input, vec2 Dir, float Radius)
{
        const float Len = length(Dir);
        if(Len <= 0.0f)
                return;
        Input.m_TargetX = (int)(Dir.x / Len * Radius);
        Input.m_TargetY = (int)(Dir.y / Len * Radius);
}

void CBotNet::ApplyMoonwalk(CNetObj_PlayerInput &Input, const CNetObj_PlayerInput &Last, bool Left, bool Right)
{
        if(g_Config.m_KxMoonwalk && Left && Right)
                Input.m_Direction = Last.m_Direction ? -Last.m_Direction : 1;
}

void CBotNet::ApplyQuickStop(CNetObj_PlayerInput &Input, float VelocityX, bool CanMove, bool Grounded)
{
        if(!g_Config.m_KxQuickStop || !CanMove || Input.m_Direction != 0)
                return;
        if(g_Config.m_KxQuickStopGrounded && !Grounded)
                return;
        Input.m_Direction = VelocityX > 1.0f ? -1 : (VelocityX < -1.0f ? 1 : 0);
}

CNetObj_PlayerInput CBotNet::JetRide(CNetObj_PlayerInput Input)
{
        CGameClient *pGame = GameClient();
        const int Slot = g_Config.m_ClDummy;
        const int Id = pGame->m_aLocalIds[Slot];
        if(Id < 0 || Id >= MAX_CLIENTS)
                return Input;
        const bool Playing = (Input.m_PlayerFlags & PLAYERFLAG_PLAYING) && !pGame->m_Snap.m_SpecInfo.m_Active;
        const vec2 Pos = pGame->m_aClients[Id].m_Predicted.m_Pos;
        if(!g_Config.m_KxJetRide || !Playing)
        {
                if(m_JetRideActive)
                {
                        m_JetRideActive = false;
                        Input.m_Fire = 0;
                }
                m_JetRidePos = Pos;
                return Input;
        }
        if(KxFunctionFrozen(pGame, Id) || m_JetRidePos == vec2(0, 0) || distance(Pos, m_JetRidePos) > 210.0f)
        {
                m_JetRidePos = Pos;
                return Input;
        }
        CCharacter *pLocal = pGame->m_PredictedWorld.GetCharacterById(Id);
        if(!pLocal)
                return Input;
        if(pLocal->GetWeaponAmmo(pLocal->GetActiveWeapon()) == 0 || !pLocal->Core()->m_Jetpack)
        {
                m_JetRidePos = Pos;
                return Input;
        }
        if(pGame->m_aClients[Id].m_RenderCur.m_Weapon != WEAPON_GUN || !pLocal->GetWeaponGot(WEAPON_GUN))
                return Input;

        KxAimAt(Input, vec2(0, 1), pGame->m_Controls.GetMaxMouseDistance());
        m_JetRideActive = true;
        if(pGame->Input()->KeyIsPressed(KEY_W))
                m_JetRidePos.y -= 5.0f;
        if(pGame->Input()->KeyIsPressed(KEY_S))
                m_JetRidePos.y += 5.0f;
        if(pGame->Input()->KeyIsPressed(KEY_D))
                m_JetRidePos.x += 5.0f;
        if(pGame->Input()->KeyIsPressed(KEY_A))
                m_JetRidePos.x -= 5.0f;

        const vec2 MouseDirection = normalize(pGame->m_Controls.m_aMousePos[Slot]);
        const float Force = (pGame->m_aTuning[Slot].m_JetpackStrength / 100.0f) / 6.11f;
        vec2 Vel = pGame->m_aClients[Id].m_Predicted.m_Vel;
        Vel.x -= MouseDirection.x * Force;
        if(Vel.x + Pos.x - m_JetRidePos.x > 1.0f)
                Input.m_Direction = -1;
        else
                Input.m_Direction = m_JetRidePos.x - Pos.x - Vel.x > 1.0f ? 1 : 0;
        float TargetVelocity = std::max(std::abs(Pos.y - m_JetRidePos.y) / 6.685f, 1.0f);
        if(Pos.y > m_JetRidePos.y)
                TargetVelocity *= -0.55f;
        else if(Pos.y < m_JetRidePos.y)
                TargetVelocity *= 0.55f;
        else
                TargetVelocity = 0.0f;
        Input.m_Fire = Vel.y + MouseDirection.y * Force <= TargetVelocity ? 0 : 1;
        return Input;
}

CNetObj_PlayerInput CBotNet::HookRide(CNetObj_PlayerInput Input)
{
        CGameClient *pGame = GameClient();
        const int Slot = g_Config.m_ClDummy;
        const int Id = pGame->m_aLocalIds[Slot];
        if(Id < 0 || Id >= MAX_CLIENTS)
                return Input;
        const bool Playing = (Input.m_PlayerFlags & PLAYERFLAG_PLAYING) && !pGame->m_Snap.m_SpecInfo.m_Active;
        const vec2 Pos = pGame->m_aClients[Id].m_Predicted.m_Pos;
        const vec2 Velocity = pGame->m_aClients[Id].m_Predicted.m_Vel;
        if(!g_Config.m_KxHookRide || !Playing)
        {
                if(m_HookRideActive)
                {
                        m_HookRideActive = false;
                        Input.m_Hook = 0;
                }
                m_HookRidePos = Pos;
                return Input;
        }
        if(!KxFunctionFrozen(pGame, Id) && m_HookRidePos != vec2(0, 0) &&
                std::abs(Pos.x - m_HookRidePos.x) <= 10.0f)
        {
                m_HookRideActive = true;
                if(pGame->Input()->KeyIsPressed(KEY_D))
                        m_HookRidePos.x += 5.5f;
                if(pGame->Input()->KeyIsPressed(KEY_A))
                        m_HookRidePos.x -= 5.5f;
                if(pGame->Input()->KeyIsPressed(KEY_W))
                        m_HookRidePos.y -= 3.5f;
                if(pGame->Input()->KeyIsPressed(KEY_S))
                        m_HookRidePos.y += 3.5f;

                CCollision *pCollision = pGame->Collision();
                float Range = pGame->m_aTuning[Slot].m_HookLength;
                const int LastIndex = pCollision->GetPureMapIndex(Pos + vec2(Range, Range));
                vec2 Best(0, 0);
                for(int Index = 0; Index < LastIndex; ++Index)
                {
                        if(pCollision->GetTileIndex(Index) != TILE_SOLID)
                                continue;
                        const vec2 Point = pCollision->GetPos(Index);
                        if(Point.y > Pos.y)
                                continue;
                        const float Dist = distance(Point, Pos);
                        if(Dist > Range)
                                continue;
                        const vec2 Delta = Point - Pos;
                        const float Degrees = std::atan2(Delta.y, Delta.x) * 180.0f / pi + 90.0f;
                        if(Degrees > 45.0f && Degrees < 315.0f)
                                continue;
                        if(pCollision->IntersectLine(Pos, Point, nullptr, nullptr) == TILE_NOHOOK)
                                continue;
                        Range = Dist;
                        Best = Point;
                }
                if(Best != vec2(0, 0))
                {
                        if(Pos.x + Velocity.x - m_HookRidePos.x > 1.0f)
                                Input.m_Direction = -1;
                        else if(m_HookRidePos.x - Pos.x + Velocity.x > 1.0f)
                                Input.m_Direction = 1;
                        float TargetVelocity = std::max(std::abs(Pos.y - m_HookRidePos.y) / 6.685f, 1.0f);
                        if(Pos.y > m_HookRidePos.y)
                                TargetVelocity *= -0.55f;
                        else if(Pos.y < m_HookRidePos.y)
                                TargetVelocity *= 0.55f;
                        else
                                TargetVelocity = 0.0f;
                        if(TargetVelocity < Velocity.y)
                        {
                                KxAimAt(Input, Best - Pos, pGame->m_Controls.GetMaxMouseDistance());
                                Input.m_Hook = 1;
                                return Input;
                        }
                }
                Input.m_Hook = 0;
        }
        else
                m_HookRidePos = Pos;
        return Input;
}

bool CBotNet::UpdateFastInput()
{
        if(!g_Config.m_KxFastInput || GameClient()->m_Tas.IsPlaying())
                return false;
        CControls &Controls = GameClient()->m_Controls;
        const int Slot = g_Config.m_ClDummy;
        // Build the input this tick is about to send, then compare the action
        // fields with the previous cache (aim is not part of the comparison).
        CNetObj_PlayerInput Input = Controls.m_aInputData[Slot];
        Input.m_Direction = (Controls.m_aInputDirectionRight[Slot] != 0) - (Controls.m_aInputDirectionLeft[Slot] != 0);
        if(g_Config.m_ClSubTickAiming)
        {
                Input.m_TargetX = (int)Controls.m_aMousePos[Slot].x;
                Input.m_TargetY = (int)Controls.m_aMousePos[Slot].y;
        }
        const bool Changed = Input.m_Direction != m_FastInput.m_Direction ||
                             Input.m_Jump != m_FastInput.m_Jump ||
                             Input.m_Fire != m_FastInput.m_Fire ||
                             Input.m_Hook != m_FastInput.m_Hook ||
                             Input.m_WantedWeapon != m_FastInput.m_WantedWeapon ||
                             Input.m_NextWeapon != m_FastInput.m_NextWeapon ||
                             Input.m_PrevWeapon != m_FastInput.m_PrevWeapon;
        m_FastInput = Input;
        return Changed;
}

void CBotNet::UpdateFunctions()
{
        CGameClient *pGame = GameClient();
        const int Slot = g_Config.m_ClDummy;
        const int ClientId = pGame->m_aLocalIds[Slot];
        const int64_t Now = time_get();
        const int64_t Frequency = time_freq();

        // Auto Team: only leave team 0, prefer the configured team, otherwise
        // pick a free one. The 3 s retry covers an unacknowledged command.
        if(!g_Config.m_KxAutoTeam || ClientId < 0 || pGame->m_Teams.Team(ClientId) != 0)
                m_LastTeamAttempt = 0;
        else if((pGame->m_Controls.m_aInputData[Slot].m_PlayerFlags & PLAYERFLAG_PLAYING) &&
                (m_LastTeamAttempt == 0 || Now - m_LastTeamAttempt >= 3 * Frequency))
        {
                bool aOccupied[64] = {false};
                for(int Id = 0; Id < MAX_CLIENTS; ++Id)
                {
                        if(Id == ClientId || !pGame->m_aClients[Id].m_Active)
                                continue;
                        const int Team = pGame->m_Teams.Team(Id);
                        if(Team > 0 && Team < 64)
                                aOccupied[Team] = true;
                }
                int aEmpty[63];
                int NumEmpty = 0;
                for(int Team = 1; Team < 64; ++Team)
                        if(!aOccupied[Team])
                                aEmpty[NumEmpty++] = Team;
                m_LastTeamAttempt = Now;
                if(NumEmpty == 0)
                        pGame->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "AutoTeam", "No empty team found");
                else
                {
                        const int Preferred = g_Config.m_KxAutoTeamPreferred;
                        const int Team = Preferred > 0 && Preferred < 64 && !aOccupied[Preferred] ?
                                                 Preferred : aEmpty[rand() % NumEmpty];
                        char aCommand[32];
                        str_format(aCommand, sizeof(aCommand), "/team %d", Team);
                        pGame->m_Chat.SendChat(0, aCommand);
                        pGame->m_Chat.SendChat(0, "/lock");
                }
        }

        if(!g_Config.m_KxAntiAfk || !pGame->m_Snap.m_pLocalCharacter || pGame->m_Snap.m_SpecInfo.m_Active)
        {
                m_AntiAfkStarted = 0;
                m_AntiAfkNegative = false;
        }
        else if(m_AntiAfkStarted == 0)
                m_AntiAfkStarted = Now;
        else if(Now - m_AntiAfkStarted >= (int64_t)g_Config.m_KxAntiAfkSeconds * Frequency)
        {
                const float Sign = m_AntiAfkNegative ? -1.0f : 1.0f;
                const vec2 Step = vec2((1 + rand() % 50) * Sign, (1 + rand() % 50) * Sign);
                const vec2 Direction = pGame->m_Controls.m_aMousePos[Slot] + Step;
                const float Len = length(Direction);
                if(Len > 0.0f)
                {
                        const float Radius = pGame->m_Controls.GetMaxMouseDistance();
                        pGame->m_Controls.m_aMousePos[Slot] = vec2((int)(Direction.x / Len * Radius), (int)(Direction.y / Len * Radius));
                }
                m_AntiAfkNegative = !m_AntiAfkNegative;
                m_AntiAfkStarted = Now;
        }

        const int Seconds = pGame->m_Voting.SecondsLeft();
        if(Seconds < 0)
        {
                m_AutoVoted = false;
                m_aAutoVoteDescription[0] = '\0';
        }
        else if(str_comp(m_aAutoVoteDescription, pGame->m_Voting.VoteDescription()) != 0 || Seconds > m_AutoVoteLastSeconds)
        {
                m_AutoVoted = false;
                str_copy(m_aAutoVoteDescription, pGame->m_Voting.VoteDescription(), sizeof(m_aAutoVoteDescription));
        }
        m_AutoVoteLastSeconds = Seconds;
        if(g_Config.m_KxAutoVote && Seconds >= 0 && !m_AutoVoted && !pGame->m_Voting.TakenChoice())
        {
                pGame->m_Voting.Vote(g_Config.m_KxAutoVoteF4 ? -1 : 1);
                m_AutoVoted = true;
        }

        if(!g_Config.m_KxAutoVoteKick || Seconds >= 0)
                m_LastKickAttempt = 0;
        else if(m_LastKickAttempt == 0 || Now - m_LastKickAttempt >= 3 * Frequency)
        {
                int Target = g_Config.m_KxAutoVoteKickTarget;
                bool Ok = true;
                if(g_Config.m_KxAutoVoteKickMode == 1)
                        Ok = Target != ClientId && Target >= 0 && Target < MAX_CLIENTS && pGame->m_aClients[Target].m_Active;
                else
                {
                        int aIds[MAX_CLIENTS];
                        int Num = 0;
                        for(int Id = 0; Id < MAX_CLIENTS; ++Id)
                                if(Id != ClientId && pGame->m_aClients[Id].m_Active &&
                                        pGame->m_aClients[Id].m_Team != TEAM_SPECTATORS &&
                                        pGame->m_Teams.SameTeam(Id, ClientId))
                                        aIds[Num++] = Id;
                        Ok = Num > 0;
                        if(Ok)
                                Target = aIds[rand() % Num];
                }
                if(Ok)
                {
                        m_LastKickAttempt = Now;
                        char aCommand[192];
                        str_format(aCommand, sizeof(aCommand), "callvote kick %d \"%s\"", Target, g_Config.m_KxAutoVoteKickReason);
                        pGame->Console()->ExecuteLine(aCommand, IConsole::CLIENT_ID_UNSPECIFIED);
                }
        }

        // Auto Verify: visit the verification site once per session so DDOS
        // protected servers accept this IP. Fire and forget — the request only
        // has to reach the site, so nothing blocks on it.
        if(g_Config.m_KxAutoVerify && !m_VerifyRequested)
        {
                m_VerifyRequested = true;
                std::shared_ptr<IHttpRequest> pRequest = HttpGet("https://ger10.ddnet.tw/");
                pRequest->Timeout(CTimeout{10000, 0, 8000, 10});
                Http()->Run(pRequest);
                m_pVerifyRequest = pRequest;
        }
        else if(m_pVerifyRequest && m_pVerifyRequest->Done())
        {
                if(m_pVerifyRequest->State() == EHttpState::DONE || ++m_VerifyFailures >= 3)
                        m_pVerifyRequest = nullptr;
                else
                        m_VerifyRequested = false;
        }
}
