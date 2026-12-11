#include "fun.h"

#include <base/math.h>
#include <base/str.h>
#include <base/time.h>

#include <engine/client.h>
#include <engine/shared/config.h>

#include <game/client/gameclient.h>
#include <game/client/prediction/entities/character.h>
#include <game/collision.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

CFun::CPlayerFilters CFun::PlayerFilters(bool Bonk)
{
	if(Bonk)
		return {&g_Config.m_KxBonkRadius, &g_Config.m_KxBonkDDraceTeam, &g_Config.m_KxBonkDDraceTeamId,
			&g_Config.m_KxBonkTeam, &g_Config.m_KxBonkFriend, &g_Config.m_KxBonkDummy, &g_Config.m_KxBonkClanmate,
			&g_Config.m_KxBonkFreeze, &g_Config.m_KxBonkOffWhileFreeze, &g_Config.m_KxBonkFngFreeze,
			&g_Config.m_KxBonkTargets, g_Config.m_KxBonkTargetIds, sizeof(g_Config.m_KxBonkTargetIds), &g_Config.m_KxBonkVertical};
	return {&g_Config.m_KxPlayerCopyRadius, &g_Config.m_KxPlayerCopyDDraceTeam, &g_Config.m_KxPlayerCopyDDraceTeamId,
		&g_Config.m_KxPlayerCopyTeam, &g_Config.m_KxPlayerCopyFriend, &g_Config.m_KxPlayerCopyDummy, &g_Config.m_KxPlayerCopyClanmate,
		&g_Config.m_KxPlayerCopyFreeze, &g_Config.m_KxPlayerCopyOffWhileFreeze, &g_Config.m_KxPlayerCopyFngFreeze,
		&g_Config.m_KxPlayerCopyTargets, g_Config.m_KxPlayerCopyTargetIds, sizeof(g_Config.m_KxPlayerCopyTargetIds), &g_Config.m_KxPlayerCopyVertical};
}

std::array<int, 16> CFun::EmoteOrder()
{
	std::array<int, 16> Order{};
	unsigned Seen = 0;
	int Count = 0;
	const char *p = g_Config.m_KxEmoteSpamOrder;
	while(*p)
	{
		while(*p == ' ' || *p == ',' || *p == ';')
			++p;
		if(!*p)
			break;
		const char *pEnd = p;
		while(*pEnd && *pEnd != ' ' && *pEnd != ',' && *pEnd != ';')
			++pEnd;
		int Id = -1;
		char aId[16];
		const int Length = static_cast<int>(pEnd - p);
		if(Length < static_cast<int>(sizeof(aId)))
			str_copy(aId, p, Length + 1);
		if(Length < static_cast<int>(sizeof(aId)) && str_toint(aId, &Id) && Id >= 0 && Id < 16 && !(Seen & (1u << Id)))
		{
			Order[Count++] = Id;
			Seen |= 1u << Id;
		}
		p = pEnd;
	}
	for(int Id = 0; Id < 16; ++Id)
		if(!(Seen & (1u << Id)))
			Order[Count++] = Id;
	return Order;
}

void CFun::SaveEmoteOrder(const std::array<int, 16> &Order)
{
	char aOrder[128] = {};
	for(int Id : Order)
	{
		char aId[8];
		str_format(aId, sizeof(aId), "%s%d", aOrder[0] ? "," : "", Id);
		str_append(aOrder, aId, sizeof(aOrder));
	}
	str_copy(g_Config.m_KxEmoteSpamOrder, aOrder, sizeof(g_Config.m_KxEmoteSpamOrder));
}

void CFun::OnReset()
{
	m_aBonk = {};
	m_aCopy = {};
	m_LastEmote = 0;
	m_LastEmoteId = -1;
	m_EmoteMode = -1;
	m_EmoteDummy = -1;
}

bool CFun::Frozen(int ClientId, bool Fng) const
{
	const CGameClient *pGame = GameClient();
	return pGame->m_aClients[ClientId].m_FreezeEnd != 0 || pGame->m_aClients[ClientId].m_LiveFrozen ||
	       (Fng && pGame->m_Snap.m_aCharacters[ClientId].m_Cur.m_Weapon == WEAPON_NINJA);
}

int CFun::FindTarget(const CPlayerFilters &Filters) const
{
	CGameClient *pGame = GameClient();
	const int Local = pGame->m_Snap.m_LocalClientId;
	if(Local < 0 || Local >= MAX_CLIENTS || (*Filters.m_pOffWhileFreeze && Frozen(Local, *Filters.m_pFngFreeze != 0)))
		return -1;
	const CCharacter *pMe = pGame->m_PredictedWorld.GetCharacterById(Local);
	if(!pMe)
		return -1;
	const vec2 MyPos = pMe->Core()->m_Pos;
	const float Intra = Client()->IntraGameTick(g_Config.m_ClDummy);
	float BestDistance = static_cast<float>(*Filters.m_pRadius) * *Filters.m_pRadius;
	int Best = -1;
	std::array<bool, MAX_CLIENTS> TargetIds{};
	bool AnyId = false;
	const char *pIds = Filters.m_pTargetIds;
	while(*pIds)
	{
		while(*pIds == ' ' || *pIds == ',' || *pIds == ';')
			++pIds;
		if(*pIds >= '0' && *pIds <= '9')
		{
			const int Id = str_toint(pIds);
			if(Id >= 0 && Id < MAX_CLIENTS && pGame->m_aClients[Id].m_Active)
			{
				AnyId = true;
				TargetIds[Id] = true;
			}
		}
		while(*pIds && *pIds != ' ' && *pIds != ',' && *pIds != ';')
			++pIds;
	}
	for(int Id = 0; Id < MAX_CLIENTS; ++Id)
	{
		if(Id == Local || !pGame->m_aClients[Id].m_Active || !pGame->m_Snap.m_aCharacters[Id].m_Active)
			continue;
		const auto &Character = pGame->m_Snap.m_aCharacters[Id];
		const vec2 Pos = mix(vec2(Character.m_Prev.m_X, Character.m_Prev.m_Y), vec2(Character.m_Cur.m_X, Character.m_Cur.m_Y), Intra);
		if((*Filters.m_pVertical == 0 && Pos.y <= MyPos.y) || (*Filters.m_pVertical == 1 && Pos.y >= MyPos.y))
			continue;
		const float Distance = distance_squared(MyPos, Pos);
		if(Distance > BestDistance || (Best >= 0 && Distance == BestDistance) || Collision()->IntersectLineTeleHook(MyPos, Pos, nullptr, nullptr))
			continue;
		const auto &Player = pGame->m_aClients[Id];
		const int MyTeam = pGame->m_aClients[Local].m_Team;
		if((*Filters.m_pTeam == 1 && Player.m_Team != MyTeam) || (*Filters.m_pTeam == 2 && Player.m_Team == MyTeam) ||
			(*Filters.m_pTeam == 3 && Player.m_Team != TEAM_BLUE) || (*Filters.m_pTeam == 4 && Player.m_Team != TEAM_RED))
			continue;
		const bool SameTeam = pGame->m_Teams.SameTeam(Local, Id);
		if((*Filters.m_pDDraceTeam == 1 && !SameTeam) || (*Filters.m_pDDraceTeam == 2 && SameTeam) ||
			(*Filters.m_pDDraceTeam == 3 && pGame->m_Teams.Team(Id) != *Filters.m_pDDraceTeamId))
			continue;
		bool Dummy = false;
		for(int LocalId : pGame->m_aLocalIds)
			Dummy |= LocalId == Id;
		const bool Clanmate = str_comp(Player.m_aClan, pGame->m_aClients[Local].m_aClan) == 0;
		const bool Freeze = Frozen(Id, *Filters.m_pFngFreeze != 0);
		if((*Filters.m_pFriend == 1 && Player.m_Friend) || (*Filters.m_pFriend == 2 && !Player.m_Friend) ||
			(*Filters.m_pDummy == 1 && Dummy) || (*Filters.m_pDummy == 2 && !Dummy) ||
			(*Filters.m_pClanmate == 1 && Clanmate) || (*Filters.m_pClanmate == 2 && !Clanmate) ||
			(*Filters.m_pFreeze == 1 && !Freeze) || (*Filters.m_pFreeze == 2 && Freeze) ||
			(AnyId && *Filters.m_pTargets == 1 && !TargetIds[Id]) || (AnyId && *Filters.m_pTargets == 2 && TargetIds[Id]))
			continue;
		Best = Id;
		BestDistance = Distance;
	}
	return Best;
}

int CFun::BonkHook(CBonkState &State, const CCharacterCore &Core, int Target, int Tick)
{
	if(State.m_ReleaseTick >= 0)
	{
		if(Tick <= State.m_ReleaseTick || Core.m_HookState != HOOK_IDLE)
			return 0;
		State.m_ReleaseTick = -1;
		return 1;
	}
	const bool Wrong = Core.m_HookState == HOOK_GRABBED && Core.HookedPlayer() != Target;
	const bool Expiring = Core.m_HookState == HOOK_GRABBED && Core.HookedPlayer() >= 0 && !Core.m_EndlessHook &&
			      Core.m_HookTick > SERVER_TICK_SPEED + SERVER_TICK_SPEED / 5;
	const bool Retracted = Core.m_HookState == HOOK_RETRACTED ||
			       (Core.m_HookState >= HOOK_RETRACT_START && Core.m_HookState < HOOK_FLYING);
	if(Wrong || Expiring || Retracted || (State.m_Hook && Core.m_HookState == HOOK_IDLE))
	{
		State.m_ReleaseTick = Tick;
		return 0;
	}
	return 1;
}

void CFun::ApplyInput(CNetObj_PlayerInput &Input)
{
	const int Dummy = g_Config.m_ClDummy;
	CGameClient *pGame = GameClient();
	if(Dummy < 0 || Dummy >= MAX_DUMMIES)
		return;
	if(Client()->State() != IClient::STATE_ONLINE || !(Input.m_PlayerFlags & PLAYERFLAG_PLAYING) ||
		pGame->m_Snap.m_SpecInfo.m_Active || pGame->m_Tas.IsJoined() || pGame->m_Tas.IsRealPlaying() || pGame->m_Tas.IsPreparing())
	{
		m_aCopy[Dummy] = {};
		m_aBonk[Dummy] = {};
		return;
	}
	const int Local = pGame->m_Snap.m_LocalClientId;
	if(Local < 0 || Local >= MAX_CLIENTS)
		return;
	CCharacter *pMe = pGame->m_PredictedWorld.GetCharacterById(Local);
	if(!pMe)
	{
		m_aCopy[Dummy] = {};
		m_aBonk[Dummy] = {};
		return;
	}
	const int Tick = Client()->PredGameTick(Dummy);
	auto &Copy = m_aCopy[Dummy];
	const int CopyTarget = g_Config.m_KxPlayerCopyMoves ? FindTarget(PlayerFilters(false)) : -1;
	if(CopyTarget >= 0)
	{
		const auto &Character = pGame->m_Snap.m_aCharacters[CopyTarget];
		if(Copy.m_Target != CopyTarget || Tick < Copy.m_LastTick)
		{
			Copy = {};
			Copy.m_Target = CopyTarget;
			Copy.m_AttackTick = Character.m_Cur.m_AttackTick;
			Copy.m_Fire = Input.m_Fire;
		}
		if(Tick != Copy.m_LastTick)
		{
			const bool Fire = Character.m_Cur.m_AttackTick > 0 && Character.m_Cur.m_AttackTick != Copy.m_AttackTick;
			Copy.m_Fire = (Copy.m_Fire + ((Copy.m_Fire & 1) != static_cast<int>(Fire) ? 1 : 0) + (Fire && (Copy.m_Fire & 1) ? 2 : 0)) & 0x3f;
			Copy.m_AttackTick = Character.m_Cur.m_AttackTick;
			Copy.m_LastTick = Tick;
		}
		Input.m_Direction = Character.m_Cur.m_Direction;
		Input.m_Jump = Character.m_Cur.m_Jumped & 1;
		Input.m_Hook = Character.m_Cur.m_HookState > HOOK_IDLE;
		Input.m_Fire = Copy.m_Fire;
		Input.m_WantedWeapon = Character.m_Cur.m_Weapon + 1;
		const float Angle = Character.m_Cur.m_Angle / 256.0f;
		Input.m_TargetX = round_to_int(std::cos(Angle) * 1000.0f);
		Input.m_TargetY = round_to_int(std::sin(Angle) * 1000.0f);
		if(Character.m_HasExtendedData && (Character.m_ExtendedData.m_TargetX || Character.m_ExtendedData.m_TargetY))
		{
			Input.m_TargetX = Character.m_ExtendedData.m_TargetX;
			Input.m_TargetY = Character.m_ExtendedData.m_TargetY;
		}
		Copy.m_Owned = true;
	}
	else if(Copy.m_Owned)
	{
		Input.m_Jump = Input.m_Hook = 0;
		Input.m_Fire = (Copy.m_Fire + (Copy.m_Fire & 1)) & 0x3f;
		Input.m_WantedWeapon = 0;
		Copy = {};
	}

	auto &Bonk = m_aBonk[Dummy];
	const int Target = g_Config.m_KxBonkBot ? FindTarget(PlayerFilters(true)) : -1;
	if(Target < 0)
	{
		if(Bonk.m_Hook)
			Input.m_Hook = 0;
		Bonk = {};
		return;
	}
	const auto &Character = pGame->m_Snap.m_aCharacters[Target];
	const float Intra = Client()->IntraGameTick(Dummy);
	const vec2 TargetPos = mix(vec2(Character.m_Prev.m_X, Character.m_Prev.m_Y), vec2(Character.m_Cur.m_X, Character.m_Cur.m_Y), Intra);
	const vec2 Offset = TargetPos - pMe->Core()->m_Pos;
	if(Bonk.m_Target != Target || Tick < Bonk.m_LastTick)
	{
		const bool Release = Bonk.m_Target >= 0 && pMe->Core()->m_HookState != HOOK_IDLE;
		Bonk = {};
		Bonk.m_Target = Target;
		if(Release)
			Bonk.m_ReleaseTick = Tick;
	}
	const float Distance = length(Offset);
	const int Min = std::min(g_Config.m_KxBonkSpeedMin, g_Config.m_KxBonkSpeedMax);
	const int Max = std::max(g_Config.m_KxBonkSpeedMin, g_Config.m_KxBonkSpeedMax);
	if(Distance < Min)
		Bonk.m_Away = true;
	else if(Distance > Max)
		Bonk.m_Away = false;
	if(Offset.x != 0.0f)
		Bonk.m_Side = Offset.x > 0.0f ? 1 : -1;
	Input.m_Direction = Bonk.m_Away ? -Bonk.m_Side : Bonk.m_Side;
	if(g_Config.m_KxBonkHook)
	{
		if(Tick != Bonk.m_LastTick)
			Bonk.m_Hook = BonkHook(Bonk, *pMe->Core(), Target, Tick);
		Input.m_Hook = Bonk.m_Hook;
		Input.m_TargetX = round_to_int(Offset.x);
		Input.m_TargetY = round_to_int(Offset.y);
		if(!Input.m_TargetX && !Input.m_TargetY)
			Input.m_TargetX = Bonk.m_Side;
		if(!g_Config.m_KxBonkSilent)
			pGame->m_Controls.m_aMousePos[Dummy] = vec2(Input.m_TargetX, Input.m_TargetY);
	}
	else
	{
		if(Bonk.m_Hook)
			Input.m_Hook = 0;
		Bonk.m_Hook = 0;
		Bonk.m_ReleaseTick = -1;
	}
	Bonk.m_LastTick = Tick;
}

void CFun::OnUpdate()
{
	CGameClient *pGame = GameClient();
	if(!g_Config.m_KxEmoteSpam || Client()->State() != IClient::STATE_ONLINE ||
		pGame->m_Snap.m_SpecInfo.m_Active || !pGame->m_Snap.m_pLocalCharacter ||
		pGame->m_Tas.IsJoined() || pGame->m_Tas.IsRealPlaying() || pGame->m_Tas.IsPreparing())
	{
		m_LastEmote = 0;
		m_LastEmoteId = -1;
		m_EmoteMode = -1;
		return;
	}
	if(m_EmoteMode != g_Config.m_KxEmoteSpamMode || m_EmoteDummy != g_Config.m_ClDummy)
	{
		m_LastEmoteId = -1;
		m_LastEmote = 0;
		m_EmoteMode = g_Config.m_KxEmoteSpamMode;
		m_EmoteDummy = g_Config.m_ClDummy;
	}
	const int64_t Now = time_get();
	if(m_LastEmote && Now - m_LastEmote < static_cast<int64_t>(g_Config.m_KxEmoteSpamDelay) * time_freq() / 1000)
		return;
	const auto Order = EmoteOrder();
	std::array<int, 16> Enabled{};
	int Count = 0;
	int Previous = -1;
	for(int Id : Order)
	{
		if(!(g_Config.m_KxEmoteSpamMask & (1 << Id)))
			continue;
		if(Id == m_LastEmoteId)
			Previous = Count;
		Enabled[Count++] = Id;
	}
	if(!Count)
		return;
	const int Index = g_Config.m_KxEmoteSpamMode == 0 ? std::rand() % Count : (Previous + 1) % Count;
	m_LastEmoteId = Enabled[Index];
	m_LastEmote = Now;
	pGame->m_Emoticon.Emote(m_LastEmoteId);
}
