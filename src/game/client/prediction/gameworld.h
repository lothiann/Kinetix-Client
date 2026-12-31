/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#ifndef GAME_CLIENT_PREDICTION_GAMEWORLD_H
#define GAME_CLIENT_PREDICTION_GAMEWORLD_H

#include <game/gamecore.h>
#include <game/teamscore.h>

#include <list>
#include <memory>
#include <vector>

class CCollision;
class CCharacter;
class CEntity;
class CMapBugs;
class CRtPfSimulationSnapshot;

// One map-owned beam or mover, never a player's transient weapon laser.
// Angle is in half degrees; DDNet advances these objects every 0.15s.
struct SMapMotion
{
	int m_Cell = 0, m_Layer = 0, m_Kind = 0, m_Side = 0, m_Number = 0;
	vec2 m_Pos{}, m_Vel{}, m_End{};
	int m_Angle = 0, m_Turn = 0, m_Length = 0, m_MaxLength = 0, m_Speed = 0, m_Remainder = 0;
	int m_Target = -1, m_LastFire = 0;
	bool m_Enabled = true, m_Observed = false;

	bool SameSource(const SMapMotion &Other) const;
	bool IsLight() const;
	bool Moving() const;
	void Advance(const CCollision &Collision, int Steps);
	void Clip(const CCollision &Collision);
};

class CGameWorld
{
public:
	enum
	{
		ENTTYPE_PROJECTILE = 0,
		ENTTYPE_LASER,
		ENTTYPE_DOOR,
		ENTTYPE_DRAGGER,
		ENTTYPE_LIGHT,
		ENTTYPE_GUN,
		ENTTYPE_PLASMA,
		ENTTYPE_PICKUP,
		ENTTYPE_FLAG,
		ENTTYPE_CHARACTER,
		NUM_ENTTYPES
	};

	CWorldCore m_Core;
	CTeamsCore m_Teams;

	CGameWorld();
	~CGameWorld();
	void Init(CCollision *pCollision, CTuningParams *pTuningList, const CMapBugs *pMapBugs);

	struct SPredictionConfig
	{
		int m_SvDeepfly = 0;
		int m_SvFreezeDelay = 0;
		int m_SvHit = 0;
		int m_SvDraggerRange = 0;
		int m_ClAntiPingPlayers = 0;
		int m_ClPredictEvents = 0;
		int m_SndEnable = 0;
		int m_PlasmaRange = 0;
		int m_PlasmaPerSec = 0;

		bool operator==(const SPredictionConfig &) const = default;
	};

	// Reads global settings; call on the main thread.
	static SPredictionConfig CapturePredictionConfig();
	// Ordinary worlds read current settings; simulation worlds return their capture.
	SPredictionConfig PredictionConfig() const;

	CEntity *FindFirst(int Type);
	CEntity *FindLast(int Type);
	int FindEntities(vec2 Pos, float Radius, CEntity **ppEnts, int Max, int Type);
	CCharacter *IntersectCharacter(vec2 Pos0, vec2 Pos1, float Radius, vec2 &NewPos, const CCharacter *pNotThis = nullptr, int CollideWith = -1, const CCharacter *pThisOnly = nullptr);
	CEntity *IntersectEntity(vec2 Pos0, vec2 Pos1, float Radius, int Type, vec2 &NewPos, const CEntity *pNotThis = nullptr, int CollideWith = -1, const CEntity *pThisOnly = nullptr);
	void InsertEntity(CEntity *pEntity, bool Last = false);
	void RemoveEntity(CEntity *pEntity);
	void RemoveCharacter(CCharacter *pChar);
	// Rebuilds the id → character map from the entity list (used by the TAS
	// spawner after inserting/removing characters outside a world tick).
	void RefreshCharacterIds();
	void Tick();

	// DDRace
	void ReleaseHooked(int ClientId);
	std::vector<CCharacter *> IntersectedCharacters(vec2 Pos0, vec2 Pos1, float Radius, const CEntity *pNotThis = nullptr);

	int m_GameTick;

	// getter for server variables
	int GameTick() const { return m_GameTick; }
	int GameTickSpeed() const { return SERVER_TICK_SPEED; }
	const CCollision *Collision() const { return m_pCollision; }
	CCollision *Collision() { return m_pCollision; }
	CTeamsCore *Teams() { return &m_Teams; }
	std::vector<SSwitchers> &Switchers() { return m_Core.m_vSwitchers; }
	CEntity *GetEntity(int Id, int EntityType);
	CCharacter *GetCharacterById(int Id) { return (Id >= 0 && Id < MAX_CLIENTS) ? m_apCharacters[Id] : nullptr; }

	// from gamecontext
	void CreateExplosion(vec2 Pos, int Owner, int Weapon, bool NoDamage, int ActivatedTeam, CClientMask Mask, int Id = -1);

	// for client side prediction
	struct
	{
		bool m_IsDDRace;
		bool m_IsVanilla;
		bool m_IsFNG;
		bool m_InfiniteAmmo;
		bool m_PredictTiles;
		int m_PredictFreeze;
		bool m_PredictWeapons;
		bool m_PredictDDRace;
		bool m_IsSolo;
		bool m_UseTuneZones;
		bool m_BugDDRaceInput;
		bool m_NoWeakHookAndBounce;
		bool m_PredictEvents;
		bool m_PredictTeleports = false; // fake world only: tile teleport support
		bool m_OldLaser;
		// Kinetix Avoid Freeze speculative world only; ordinary prediction
		// keeps the vanilla behavior (both default to it).
		bool m_KxAfNoDeathContact = false;   // death-tile contact does not set m_IsInFreeze
		bool m_KxAfExplosionTuning = false;  // explosions use m_KxAfExplosionStrength
		float m_KxAfExplosionStrength = 0.0f;
	} m_WorldConfig;

	bool m_IsValidCopy;
	CGameWorld *m_pParent;
	CGameWorld *m_pChild;

	int m_LocalClientId;

	bool IsLocalTeam(int OwnerId) const;
	void OnModified() const;
	void NetObjBegin(CTeamsCore Teams, int LocalClientId);
	void NetCharAdd(int ObjId, CNetObj_Character *pChar, CNetObj_DDNetCharacter *pExtended, int GameTeam, bool IsLocal);
	void NetObjAdd(int ObjId, int ObjType, const void *pObjData, const CNetObj_EntityEx *pDataEx);
	void ResetDoorCollision();
	// Only private simulation worlds opt in. Live prediction supplies observations.
	void PrepareMapTimeline();
	void AdvanceMapPhase(int Steps);
	void RestoreMapTimeline(const std::vector<SMapMotion> &vObjects);
	const std::vector<SMapMotion> &MapTimeline() const { return m_vMapTimeline; }
	int NextMapPhase(const std::vector<SMapMotion> &vRecorded, int RecordedTick, int Earliest) const;
	void NetObjEnd();
	void CopyWorld(CGameWorld *pFrom);
	void CopyWorldIsolated(const CGameWorld *pFrom);
	// Independent, runnable branch with owned collision, tuning, map bugs and
	// PRNG. Includes doors; fails before changing the destination if any
	// populated entity type cannot be copied. Capture only between world ticks.
	// Ordinary sources capture global settings on the main thread; simulation
	// sources preserve their settings and can be copied by the worker.
	bool CopyWorldForSimulation(const CGameWorld &From);
	// Same runnable, independent result as CopyWorldForSimulation. Reuses this
	// world's allocations when both simulation worlds have matching entity
	// types/counts and captured settings, otherwise performs the full copy.
	// Both worlds must be between ticks; false leaves the destination unchanged.
	bool RestoreWorldForSimulation(const CGameWorld &From);
	size_t SimulationMemoryUsage(bool IncludeShared = true) const;
	// Private bytes plus shared allocations not retained by the epoch model.
	size_t SimulationMemoryUsageComparedTo(const CGameWorld &Model) const;
	CEntity *FindMatch(int ObjId, int ObjType, const void *pObjData);
	void Clear();

	const CTuningParams *TuningList() const { return m_pTuningList; }
	CTuningParams *TuningList() { return m_pTuningList; }
	// v6.2: lets the TAS playground swap in its own private tuning list, so
	// virtual-rcon "tune" never modifies the real world's tuning.
	void SetTuningList(CTuningParams *pTuningList) { m_pTuningList = pTuningList; }
	const CTuningParams *GlobalTuning() const { return &TuningList()[0]; }
	CTuningParams *GlobalTuning() { return &TuningList()[0]; }
	const CTuningParams *GetTuning(int i) const { return &TuningList()[i]; }
	CTuningParams *GetTuning(int i) { return &TuningList()[i]; }

	bool EmulateBug(int Bug) const;

	class CPredictedEvent
	{
	public:
		int m_EventId;
		vec2 m_Pos; // NetEvent's Pos are integers
		int m_Id; // identifier to prevent adding the same event multiple times
		int m_Tick;

		int m_ExtraInfo;
		bool m_Handled = false;

		CPredictedEvent(int EventId, vec2 Pos, int Id, int Tick, int ExtraInfo = -1) :
			m_EventId(EventId), m_Pos(vec2((int)Pos.x, (int)Pos.y)), m_Id(Id), m_Tick(Tick), m_ExtraInfo(ExtraInfo)
		{
		}
	};

	std::vector<CPredictedEvent> m_PredictedEvents;

	void CreatePredictedEvent(const CPredictedEvent &NewEvent);
	bool CheckPredictedEventHandled(const CPredictedEvent &CheckEvent);
	void PlayPredictedEvents(int Tick);

	void CreatePredictedSound(vec2 Pos, int SoundId, int Id = -1);
	void CreatePredictedExplosionEvent(vec2 Pos, int Id = -1);
	void CreatePredictedHammerHitEvent(vec2 Pos, int Id = -1);
	void CreatePredictedDamageIndEvent(vec2 Pos, float Angle, int Amount, int Id = -1);

private:
	friend class CRtPfSimulationSnapshot;
	struct SLightSample
	{
		vec2 m_Pos, m_End;
		int m_Tick;
	};
	std::vector<SLightSample> m_vLightSamples;
	std::vector<SMapMotion> m_vMapTimeline;
	void TickMapTimeline();
	void UpdateMapTargets();
	// Snapshot worlds are private to CRtPfSimulationSnapshot and never ticked:
	// their immutable tuning can be shared with the epoch's other checkpoints.
	bool CopyWorldForSimulation(const CGameWorld &From, bool ForSnapshot);
	struct SSimulationData;
	std::unique_ptr<SSimulationData> m_pSimulationData;

	void RemoveEntities();

	CEntity *m_pNextTraverseEntity = nullptr;
	CEntity *m_apFirstEntityTypes[NUM_ENTTYPES];

	CCharacter *m_apCharacters[MAX_CLIENTS];

	CCollision *m_pCollision;
	CTuningParams *m_pTuningList;
	const CMapBugs *m_pMapBugs;
};

class CCharOrder
{
public:
	std::list<int> m_Ids; // reverse of the order in the gameworld, since entities will be inserted in reverse
	CCharOrder()
	{
		Reset();
	}
	void Reset()
	{
		m_Ids.clear();
		for(int i = 0; i < MAX_CLIENTS; i++)
			m_Ids.push_back(i);
	}
	void GiveStrong(int c)
	{
		if(0 <= c && c < MAX_CLIENTS)
		{
			m_Ids.remove(c);
			m_Ids.push_front(c);
		}
	}
	void GiveWeak(int c)
	{
		if(0 <= c && c < MAX_CLIENTS)
		{
			m_Ids.remove(c);
			m_Ids.push_back(c);
		}
	}
	bool HasStrongAgainst(int From, int To)
	{
		for(int i : m_Ids)
		{
			if(i == To)
				return false;
			else if(i == From)
				return true;
		}
		return false;
	}
};

#endif
