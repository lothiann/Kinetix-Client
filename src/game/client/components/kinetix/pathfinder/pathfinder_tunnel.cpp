#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>

#include <utility>
#include <vector>

// =========================================================
// TUNNEL GENERATOR (Pathfinder tab — "Generate tunnel")
//
// Gradient descent over the FMM flow field gives the route
// start->finish; free space = BFS dilation of the route by
// Tunnel size; then a multi-source spread floods everything
// else (blocked only by solid tiles) into forbidden zones.
// =========================================================

namespace
{
	const int PfTunDr[] = {-1, 1, 0, 0};
	const int PfTunDc[] = {0, 0, -1, 1};
} // namespace

void CBotNet::PfGenerateTunnel()
{
	CGameClient *pGame = GameClient();
	if(!pGame)
		return;
	if(!m_MapGridLoaded)
		LoadMapGrid();
	if(!m_MapGridLoaded || m_MapWidth <= 0 || m_MapHeight <= 0 || !m_pMapGrid || !m_pFrontGrid || !m_pForbiddenGrid)
	{
		dbg_msg("pathfinder", "tunnel: map grid not loaded");
		return;
	}

	int tunnelSize = g_Config.m_KxPfTunnelSize;
	if(tunnelSize < 0)
		tunnelSize = 0;
	if(tunnelSize > 10)
		tunnelSize = 10;

	const int Size = m_MapWidth * m_MapHeight;

	// Blocked = solid only: the spread/corridor crosses freeze,
	// teleport, death and nohook tiles.
	auto fnBlocked = [&](int tx, int ty) -> bool {
		if(tx < 0 || ty < 0 || tx >= m_MapWidth || ty >= m_MapHeight)
			return true;
		int idx = ty * m_MapWidth + tx;
		return m_pMapGrid[idx] == TILE_SOLID || m_pFrontGrid[idx] == TILE_SOLID;
	};

	// Start tile = active player position (fallback: last run start).
	int startTX = -1, startTY = -1;
	int LocalID = pGame->m_Snap.m_LocalClientId;
	if(LocalID >= 0)
	{
		CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(LocalID);
		if(pChar)
		{
			startTX = (int)(pChar->GetCore().m_Pos.x / 32.0f);
			startTY = (int)(pChar->GetCore().m_Pos.y / 32.0f);
		}
	}
	if(startTX < 0 || startTY < 0 || startTX >= m_MapWidth || startTY >= m_MapHeight)
	{
		startTX = (int)(m_PfStartPos.x / 32.0f);
		startTY = (int)(m_PfStartPos.y / 32.0f);
	}
	if(startTX < 0 || startTY < 0 || startTX >= m_MapWidth || startTY >= m_MapHeight || fnBlocked(startTX, startTY))
	{
		dbg_msg("pathfinder", "tunnel: no valid start position (stand somewhere walkable)");
		return;
	}

	// Force a fresh flow field for the currently active finish sources
	// (same as PfResetRun does). Map finishes are only collected inside
	// PfComputeFlowField, so without this the tunnel demanded custom
	// finish tiles on a freshly loaded map. The field ignores painted
	// forbidden zones so regenerating a tunnel is never blocked by the
	// previous tunnel's own corridor.
	PfEditorBeginChange();

	if(m_PfFlowField)
	{
		delete[] m_PfFlowField;
		m_PfFlowField = nullptr;
	}
	m_PfFinishTiles.clear();
	PfComputeFlowField(vec2(startTX * 32.0f + 16.0f, startTY * 32.0f + 16.0f), true);
	if(!m_PfFlowField)
	{
		dbg_msg("pathfinder", "tunnel: flow field unavailable");
		PfEditorEndChange();
		return;
	}

	// Finish tiles (map + custom, active set).
	std::vector<std::pair<int, int>> vFin;
	for(const vec2 &fp : PfActiveFinishTiles())
	{
		int tx = (int)(fp.x / 32.0f);
		int ty = (int)(fp.y / 32.0f);
		if(tx >= 0 && ty >= 0 && tx < m_MapWidth && ty < m_MapHeight && !fnBlocked(tx, ty))
			vFin.push_back(std::make_pair(tx, ty));
	}
	if(vFin.empty())
	{
		dbg_msg("pathfinder", "tunnel: no finish tiles (paint custom finish tiles or play a map with finish)");
		PfEditorEndChange();
		return;
	}

	std::vector<unsigned char> corridor(Size, 0);

	if(m_PfFlowField[startTY * m_MapWidth + startTX] >= 1e17f)
	{
		dbg_msg("pathfinder", "tunnel: flow field does not reach the start (blocked by forbidden zones?)");
		PfEditorEndChange();
		return;
	}

	// Gradient descent start -> finish over the FMM field.
	int cx = startTX, cy = startTY;
	corridor[cy * m_MapWidth + cx] = 1;
	for(int step = 0; step < Size; step++)
	{
		float cur = m_PfFlowField[cy * m_MapWidth + cx];
		if(cur <= 0.0f)
			break;
		int bx = -1, by = -1;
		float bd = cur;
		for(int k = 0; k < 4; k++)
		{
			int nx = cx + PfTunDc[k], ny = cy + PfTunDr[k];
			if(nx < 0 || ny < 0 || nx >= m_MapWidth || ny >= m_MapHeight)
				continue;
			float nd = m_PfFlowField[ny * m_MapWidth + nx];
			if(nd < bd)
			{
				bd = nd;
				bx = nx;
				by = ny;
			}
		}
		if(bx < 0)
			break;
		cx = bx;
		cy = by;
		corridor[cy * m_MapWidth + cx] = 1;
	}
	if(m_PfFlowField[cy * m_MapWidth + cx] > 0.0f)
		dbg_msg("pathfinder", "tunnel: descent did not reach a finish (best %f)", m_PfFlowField[cy * m_MapWidth + cx]);

	// Free space = BFS dilation of the path by tunnelSize
	// (0 = the path line itself stays the only free tiles).
	std::vector<int> depth(Size, -1);
	std::vector<std::pair<int, int>> queue;
	queue.reserve(Size);
	for(int i = 0; i < Size; i++)
	{
		if(corridor[i])
		{
			depth[i] = 0;
			queue.push_back(std::make_pair(i % m_MapWidth, i / m_MapWidth));
		}
	}
	for(size_t qi = 0; qi < queue.size(); qi++)
	{
		int x = queue[qi].first, y = queue[qi].second;
		int d = depth[y * m_MapWidth + x];
		if(d >= tunnelSize)
			continue;
		for(int k = 0; k < 4; k++)
		{
			int nx = x + PfTunDc[k], ny = y + PfTunDr[k];
			if(nx < 0 || ny < 0 || nx >= m_MapWidth || ny >= m_MapHeight)
				continue;
			int nIdx = ny * m_MapWidth + nx;
			if(depth[nIdx] >= 0 || fnBlocked(nx, ny))
				continue;
			depth[nIdx] = d + 1;
			corridor[nIdx] = 1;
			queue.push_back(std::make_pair(nx, ny));
		}
	}

	// Spread from the corridor border through everything except solid
	// tiles and the corridor itself; everything reached is forbidden.
	std::vector<unsigned char> forbid(Size, 0);
	std::vector<unsigned char> visited(Size, 0);
	queue.clear();
	for(int y = 0; y < m_MapHeight; y++)
	{
		for(int x = 0; x < m_MapWidth; x++)
		{
			int idx = y * m_MapWidth + x;
			if(corridor[idx] || fnBlocked(x, y))
				continue;
			bool border = false;
			for(int k = 0; k < 4 && !border; k++)
			{
				int nx = x + PfTunDc[k], ny = y + PfTunDr[k];
				if(nx < 0 || ny < 0 || nx >= m_MapWidth || ny >= m_MapHeight)
					continue;
				if(corridor[ny * m_MapWidth + nx])
					border = true;
			}
			if(border)
			{
				visited[idx] = 1;
				forbid[idx] = 1;
				queue.push_back(std::make_pair(x, y));
			}
		}
	}
	for(size_t qi = 0; qi < queue.size(); qi++)
	{
		int x = queue[qi].first, y = queue[qi].second;
		for(int k = 0; k < 4; k++)
		{
			int nx = x + PfTunDc[k], ny = y + PfTunDr[k];
			if(nx < 0 || ny < 0 || nx >= m_MapWidth || ny >= m_MapHeight)
				continue;
			int nIdx = ny * m_MapWidth + nx;
			if(visited[nIdx] || corridor[nIdx] || fnBlocked(nx, ny))
				continue;
			visited[nIdx] = 1;
			forbid[nIdx] = 1;
			queue.push_back(std::make_pair(nx, ny));
		}
	}

	// Commit (overlay on top of the existing forbidden zones).
	int added = 0;
	for(int i = 0; i < Size; i++)
	{
		if(forbid[i] && !m_pForbiddenGrid[i])
		{
			int tx = i % m_MapWidth, ty = i / m_MapWidth;
			m_pForbiddenGrid[i] = 1;
			m_PfForbiddenTiles.push_back(vec2(tx * 32.0f + 16.0f, ty * 32.0f + 16.0f));
			added++;
		}
	}
	dbg_msg("pathfinder", "tunnel: +%d forbidden tiles (size %d)", added, tunnelSize);
	PfEditorEndChange();
}

void CBotNet::RtPfGenerateTunnel()
{
	CGameClient *pGame = GameClient();
	if(!pGame)
		return;
	if(!m_MapGridLoaded)
		LoadMapGrid();
	RtPfEnsureEditorGrids();
	if(!m_MapGridLoaded || !m_pMapGrid || !m_pFrontGrid || !m_pRtForbiddenGrid ||
		m_MapWidth <= 0 || m_MapHeight <= 0)
		return;

	const int Size = m_MapWidth * m_MapHeight;
	const int TunnelSize = pf_clamp(g_Config.m_KxRtPfTunnelSize, 0, 10);
	auto fnBlocked = [&](int X, int Y) {
		if(X < 0 || Y < 0 || X >= m_MapWidth || Y >= m_MapHeight)
			return true;
		const int Idx = Y * m_MapWidth + X;
		return (m_pRtForbiddenGrid && m_pRtForbiddenGrid[Idx]) ||
			m_pMapGrid[Idx] == TILE_SOLID || m_pMapGrid[Idx] == TILE_DEATH ||
			m_pMapGrid[Idx] == TILE_NOHOOK || m_pFrontGrid[Idx] == TILE_SOLID ||
			m_pFrontGrid[Idx] == TILE_DEATH;
	};

	CCharacter *pChar = pGame->m_PredictedWorld.GetCharacterById(pGame->m_Snap.m_LocalClientId);
	if(!pChar)
		return;
	const vec2 StartPos = pChar->GetCore().m_Pos;
	const int StartX = (int)(StartPos.x / 32.0f);
	const int StartY = (int)(StartPos.y / 32.0f);
	if(fnBlocked(StartX, StartY))
		return;

	std::vector<vec2> vGoals;
	const int Mode = g_Config.m_KxRtPfMode;
	if(Mode == 0)
		vGoals = RtPfActiveFinishTiles();
	else if(Mode == 1)
		vGoals.push_back(pGame->m_Controls.m_aTargetPos[g_Config.m_ClDummy]);
	else if(Mode == 2)
	{
		const int TargetId = g_Config.m_KxRtPfTargetId;
		if(TargetId >= 0 && TargetId < MAX_CLIENTS && pGame->m_Snap.m_aCharacters[TargetId].m_Active)
			vGoals.push_back(pGame->m_aClients[TargetId].m_Predicted.m_Pos);
	}
	else if(Mode == 3)
		vGoals.push_back(pGame->m_Camera.m_Center);
	if(vGoals.empty())
		return;

	// Build a tile-distance field to the active goal. This is intentionally
	// local to the RT editor: it must not read or overwrite Pathfinder's field.
	std::vector<int> vDistance(Size, -1);
	std::vector<int> vQueue;
	vQueue.reserve(Size);
	for(const vec2 &Goal : vGoals)
	{
		const int X = pf_clamp((int)(Goal.x / 32.0f), 0, m_MapWidth - 1);
		const int Y = pf_clamp((int)(Goal.y / 32.0f), 0, m_MapHeight - 1);
		const int Idx = Y * m_MapWidth + X;
		if(!fnBlocked(X, Y) && vDistance[Idx] < 0)
		{
			vDistance[Idx] = 0;
			vQueue.push_back(Idx);
		}
	}
	for(size_t Head = 0; Head < vQueue.size(); ++Head)
	{
		const int Idx = vQueue[Head];
		const int X = Idx % m_MapWidth;
		const int Y = Idx / m_MapWidth;
		for(int D = 0; D < 4; ++D)
		{
			const int NX = X + PfTunDc[D];
			const int NY = Y + PfTunDr[D];
			if(fnBlocked(NX, NY))
				continue;
			const int Next = NY * m_MapWidth + NX;
			if(vDistance[Next] < 0)
			{
				vDistance[Next] = vDistance[Idx] + 1;
				vQueue.push_back(Next);
			}
		}
	}
	const int StartIdx = StartY * m_MapWidth + StartX;
	if(vDistance[StartIdx] < 0)
		return;

	std::vector<unsigned char> vCorridor(Size, 0);
	int X = StartX;
	int Y = StartY;
	vCorridor[StartIdx] = 1;
	for(int Step = 0; Step < Size && vDistance[Y * m_MapWidth + X] > 0; ++Step)
	{
		int BestX = -1;
		int BestY = -1;
		int BestDistance = vDistance[Y * m_MapWidth + X];
		for(int D = 0; D < 4; ++D)
		{
			const int NX = X + PfTunDc[D];
			const int NY = Y + PfTunDr[D];
			if(NX < 0 || NY < 0 || NX >= m_MapWidth || NY >= m_MapHeight)
				continue;
			const int NextDistance = vDistance[NY * m_MapWidth + NX];
			if(NextDistance >= 0 && NextDistance < BestDistance)
			{
				BestDistance = NextDistance;
				BestX = NX;
				BestY = NY;
			}
		}
		if(BestX < 0)
			break;
		X = BestX;
		Y = BestY;
		vCorridor[Y * m_MapWidth + X] = 1;
	}

	// Dilate the route by Tunnel Size, then forbid the reachable complement.
	std::vector<int> vDepth(Size, -1);
	vQueue.clear();
	for(int Idx = 0; Idx < Size; ++Idx)
		if(vCorridor[Idx])
		{
			vDepth[Idx] = 0;
			vQueue.push_back(Idx);
		}
	for(size_t Head = 0; Head < vQueue.size(); ++Head)
	{
		const int Idx = vQueue[Head];
		if(vDepth[Idx] >= TunnelSize)
			continue;
		const int CX = Idx % m_MapWidth;
		const int CY = Idx / m_MapWidth;
		for(int D = 0; D < 4; ++D)
		{
			const int NX = CX + PfTunDc[D];
			const int NY = CY + PfTunDr[D];
			if(fnBlocked(NX, NY))
				continue;
			const int Next = NY * m_MapWidth + NX;
			if(vDepth[Next] < 0)
			{
				vDepth[Next] = vDepth[Idx] + 1;
				vCorridor[Next] = 1;
				vQueue.push_back(Next);
			}
		}
	}

	std::vector<unsigned char> vForbidden(Size, 0);
	std::vector<unsigned char> vVisited(Size, 0);
	vQueue.clear();
	for(int YY = 0; YY < m_MapHeight; ++YY)
		for(int XX = 0; XX < m_MapWidth; ++XX)
		{
			const int Idx = YY * m_MapWidth + XX;
			if(vCorridor[Idx] || fnBlocked(XX, YY))
				continue;
			bool Border = false;
			for(int D = 0; D < 4 && !Border; ++D)
			{
				const int NX = XX + PfTunDc[D];
				const int NY = YY + PfTunDr[D];
				if(NX >= 0 && NY >= 0 && NX < m_MapWidth && NY < m_MapHeight &&
					vCorridor[NY * m_MapWidth + NX])
					Border = true;
			}
			if(Border)
			{
				vVisited[Idx] = vForbidden[Idx] = 1;
				vQueue.push_back(Idx);
			}
		}
	for(size_t Head = 0; Head < vQueue.size(); ++Head)
	{
		const int Idx = vQueue[Head];
		const int CX = Idx % m_MapWidth;
		const int CY = Idx / m_MapWidth;
		for(int D = 0; D < 4; ++D)
		{
			const int NX = CX + PfTunDc[D];
			const int NY = CY + PfTunDr[D];
			if(fnBlocked(NX, NY))
				continue;
			const int Next = NY * m_MapWidth + NX;
			if(!vVisited[Next] && !vCorridor[Next])
			{
				vVisited[Next] = vForbidden[Next] = 1;
				vQueue.push_back(Next);
			}
		}
	}

	int Added = 0;
	for(int Idx = 0; Idx < Size; ++Idx)
		if(vForbidden[Idx] && !m_pRtForbiddenGrid[Idx])
		{
			m_pRtForbiddenGrid[Idx] = 1;
			m_RtPfForbiddenTiles.push_back(vec2((Idx % m_MapWidth) * 32.0f + 16.0f,
				(Idx / m_MapWidth) * 32.0f + 16.0f));
			++Added;
		}
	dbg_msg("rtpathfinder", "tunnel: +%d forbidden tiles (size %d)", Added, TunnelSize);
	RtPfAfterEditorChange();
}
