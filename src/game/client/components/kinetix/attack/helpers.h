#ifndef GAME_CLIENT_COMPONENTS_KINETIX_ATTACK_HELPERS_H
#define GAME_CLIENT_COMPONENTS_KINETIX_ATTACK_HELPERS_H

#include <base/vmath.h>

#include <game/client/prediction/entities/character.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

class CBotNet;
class CGameClient;
class CGameWorld;

enum class EHelpersTask
{
	IDLE,
	ESCORT,
	RESCUE,
	ATTACK,
};

// The actor and target are captured at the same completed prediction tick.
// Physics always restores the entire native world, including other players.
struct CHelpersCharacterState
{
	bool m_Present = false;
	vec2 m_Pos{};
	vec2 m_Vel{};
	vec2 m_HookPos{};
	vec2 m_HookDir{};
	int m_HookState = 0;
	int m_HookTick = 0;
	int m_HookedPlayer = -1;
	int m_Jumped = 0;
	int m_JumpedTotal = 0;
	int m_Weapon = 0;
	uint64_t m_CoreContext = 0;
	CCharacterFullState m_Character{};

	static CHelpersCharacterState Capture(const CGameWorld &World, int ClientId);
	bool Matches(const CGameWorld &World, int ClientId) const;
};

struct CHelpersSample
{
	CHelpersCharacterState m_Actor;
	CHelpersCharacterState m_Target;
};

struct CHelpersExternalInput
{
	int m_ClientId = -1;
	CNetObj_PlayerInput m_Input{};
	// Local connections hold their captured input (-1). Remote preinputs
	// apply only at their actual absolute tick, as in CGameClient::OnPredict.
	int m_Tick = -1;
};

struct CHelpersRequest
{
	std::shared_ptr<CGameWorld> m_pWorld;
	int m_ActorId = -1;
	int m_TargetId = -1;
	EHelpersTask m_Task = EHelpersTask::IDLE;
	int m_Effort = 1;
	int m_MaxTicks = 120;
	int m_MaxExpansions = 1024;
	int m_BudgetMs = 12;
	float m_FireDistance = 50.0f;
	float m_HookDistance = 380.0f;
	float m_StandDistance = 128.0f;
	std::vector<CHelpersExternalInput> m_vExternalInputs;
	// The controller returns every input already sent at RootTick+i+1.
	// False means the root/owner changed. The search may never move a prefix.
	std::function<bool(std::vector<CNetObj_PlayerInput> &)> m_GetRequiredPrefix;
};

struct CHelpersResult
{
	int m_RootTick = -1;
	bool m_ReachedGoal = false;
	int m_Expansions = 0;
	std::vector<CNetObj_PlayerInput> m_vInputs;
	// samples[0] is the root, samples[i+1] follows inputs[i].
	std::vector<CHelpersSample> m_vSamples;
	std::vector<vec2> m_vPath;
};

// Uses the Pathfinder frontier, movement actions and interpolated map guide,
// with native player interactions and Helpers-specific objectives.
bool PfRunHelpersSearch(const CHelpersRequest &Request, const std::atomic<bool> &Cancel, CHelpersResult &Result);

class CHelpersController
{
	struct CImpl;
	std::unique_ptr<CImpl> m_pImpl;

public:
	CHelpersController();
	~CHelpersController();
	void Stop();
	void Update(CBotNet &Bot, CGameClient &Game);
	void OnPrediction(CBotNet &Bot, CGameClient &Game);
	bool ApplyInput(CBotNet &Bot, CGameClient &Game, int Dummy, CNetObj_PlayerInput &Input);
};

#endif // GAME_CLIENT_COMPONENTS_KINETIX_ATTACK_HELPERS_H
