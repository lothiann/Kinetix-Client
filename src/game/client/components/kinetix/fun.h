#ifndef GAME_CLIENT_COMPONENTS_KINETIX_FUN_H
#define GAME_CLIENT_COMPONENTS_KINETIX_FUN_H

#include <engine/client/enums.h>

#include <game/client/component.h>

#include <array>
#include <cstdint>

struct CNetObj_PlayerInput;
class CCharacterCore;

class CFun : public CComponent
{
public:
	struct CPlayerFilters
	{
		int *m_pRadius;
		int *m_pDDraceTeam;
		int *m_pDDraceTeamId;
		int *m_pTeam;
		int *m_pFriend;
		int *m_pDummy;
		int *m_pClanmate;
		int *m_pFreeze;
		int *m_pOffWhileFreeze;
		int *m_pFngFreeze;
		int *m_pTargets;
		char *m_pTargetIds;
		int m_TargetIdsSize;
		int *m_pVertical;
	};

	int Sizeof() const override { return sizeof(*this); }
	void OnReset() override;
	void OnUpdate() override;
	void ApplyInput(CNetObj_PlayerInput &Input);
	static CPlayerFilters PlayerFilters(bool Bonk);
	static std::array<int, 16> EmoteOrder();
	static void SaveEmoteOrder(const std::array<int, 16> &Order);

private:
	struct CBonkState
	{
		int m_Target = -1;
		bool m_Away = false;
		int m_Side = 1;
		int m_ReleaseTick = -1;
		int m_LastTick = -1;
		int m_Hook = 0;
	};
	struct CCopyState
	{
		int m_Target = -1;
		int m_LastTick = -1;
		int m_AttackTick = -1;
		int m_Fire = 0;
		bool m_Owned = false;
	};
	std::array<CBonkState, MAX_DUMMIES> m_aBonk{};
	std::array<CCopyState, MAX_DUMMIES> m_aCopy{};
	int64_t m_LastEmote = 0;
	int m_LastEmoteId = -1;
	int m_EmoteMode = -1;
	int m_EmoteDummy = -1;
	int FindTarget(const CPlayerFilters &Filters) const;
	bool Frozen(int ClientId, bool Fng) const;
	static int BonkHook(CBonkState &State, const CCharacterCore &Core, int Target, int Tick);
};

#endif // GAME_CLIENT_COMPONENTS_KINETIX_FUN_H
