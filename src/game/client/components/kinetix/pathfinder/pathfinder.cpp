#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>

#include <cmath>
#include <cstdint>
#include <queue>
#include <unordered_map>
#include <utility>
#include <vector>

// =========================================================
// PATHFINDER GO — flow guidance and debug previews
// =========================================================
// ComputePathfinder fills the base map distance field with PfBfsFill.
// ComputeFlowForTile extracts a direction for PathfinderGo, and
// GetMovementFromFlow converts it to left/right/jump input.
//
// RenderPackage and RenderVectorField draw the cached path and field.
// The tab planner lives in pathfinder_tab.cpp and the real-time planner
// in rt_pathfinder/.
// =========================================================

// When either endpoint is outside, use sparse A* in world tiles. Keep the
// first step only, without resizing or indexing the shared base field.
static vec2 OutsideFlow(CBotNet &Bot, int X, int Y, int TargetX, int TargetY)
{
	struct SNode
	{
		int x, y;
		int64_t Cost, Estimate;
		vec2 First;
		bool operator<(const SNode &Other) const
		{
			return Estimate == Other.Estimate ? Cost < Other.Cost : Estimate > Other.Estimate;
		}
	};
	if(!Bot.IsTileWalkable(X, Y) || !Bot.IsTileWalkable(TargetX, TargetY) || Bot.IsTileFreeze(X, Y) || Bot.IsTileFreeze(TargetX, TargetY))
		return vec2(0, 0);

	// Beyond the outermost mark one unpainted copy of each edge suffices:
	// travelling farther cannot open a passage through a repeated wall.
	int Left = std::min({-1, X, TargetX}), Right = std::max({Bot.m_MapWidth, X, TargetX});
	int Top = std::min({-1, Y, TargetY}), Bottom = std::max({Bot.m_MapHeight, Y, TargetY});
	for(vec2 Center : Bot.m_PfForbiddenTiles)
	{
		const int x = (int)floorf(Center.x / 32), y = (int)floorf(Center.y / 32);
		Left = pf_min(Left, x - 1);
		Right = pf_max(Right, x + 1);
		Top = pf_min(Top, y - 1);
		Bottom = pf_max(Bottom, y + 1);
	}
	const auto Key = [](int x, int y) { return (uint64_t(uint32_t(y)) << 32) | uint32_t(x); };
	const auto Open = [&](int x, int y) {
		return x >= Left && x <= Right && y >= Top && y <= Bottom && Bot.IsTileWalkable(x, y) && !Bot.IsTileFreeze(x, y);
	};

	std::priority_queue<SNode> Queue;
	std::unordered_map<uint64_t, int64_t> Best;
	Best.emplace(Key(X, Y), 0);
	Queue.push({X, Y, 0, 0, vec2(0, 0)});
	while(!Queue.empty())
	{
		const SNode Node = Queue.top();
		Queue.pop();
		if(Node.Cost != Best.at(Key(Node.x, Node.y)))
			continue;
		if(Node.x == TargetX && Node.y == TargetY)
			return Node.First;
		for(int dy = -1; dy <= 1; ++dy)
			for(int dx = -1; dx <= 1; ++dx)
			{
				const int x = Node.x + dx, y = Node.y + dy;
				if((!dx && !dy) || !Open(x, y) || (dx && dy && (!Open(x, Node.y) || !Open(Node.x, y))))
					continue;
				const int64_t Cost = Node.Cost + (dx && dy ? 14 : 10);
				auto [It, Added] = Best.try_emplace(Key(x, y), Cost);
				if(!Added && It->second <= Cost)
					continue;
				It->second = Cost;
				const int rx = abs(TargetX - x), ry = abs(TargetY - y);
				const int Estimate = 10 * pf_max(rx, ry) + 4 * pf_min(rx, ry);
				Queue.push({x, y, Cost, Cost + Estimate, Node.Cost ? Node.First : normalize(vec2(dx, dy))});
			}
	}
	return vec2(0, 0);
}

void CBotNet::ComputePathfinder(int botTX, int botTY, int targetTX, int targetTY, CBotNetDummy &State)
{
	if(!m_MapGridLoaded || m_MapWidth <= 0 || m_MapHeight <= 0)
		return;

	State.m_LastTargetTX = targetTX;
	State.m_LastTargetTY = targetTY;
	State.m_LastBotTX = botTX;
	State.m_LastBotTY = botTY;
	State.m_RescueField = false;
	State.m_FlowThroughFreeze = false;
	State.m_PfHookTile = vec2(0, 0);
	State.m_FlowDir = vec2(0, 0);
	State.m_PathFound = false;

	if(botTX < 0 || botTY < 0 || botTX >= m_MapWidth || botTY >= m_MapHeight ||
		targetTX < 0 || targetTY < 0 || targetTX >= m_MapWidth || targetTY >= m_MapHeight)
	{
		State.m_FlowDir = OutsideFlow(*this, botTX, botTY, targetTX, targetTY);
		State.m_PathFound = State.m_FlowDir != vec2(0, 0);
		return;
	}

	if(!IsTileWalkable(targetTX, targetTY) || !IsTileWalkable(botTX, botTY))
		return;

	// Single source = the target tile; freeze tiles are WALLS — the
	// physics plan must never touch freeze.  Solver = the tab's FMM
	// fill (PfBfsFill), the same one rescue uses.
	auto fnTileWalk = [this](int x, int y) -> bool {
		return x >= 0 && y >= 0 && x < m_MapWidth && y < m_MapHeight && IsTileWalkable(x, y);
	};
	auto fnTileFreeze = [this](int x, int y) -> bool {
		return IsTileFreeze(x, y);
	};
	std::vector<std::pair<int, int>> sources{{targetTX, targetTY}};
	PfBfsFill(m_pfDist, m_MapWidth, m_MapHeight, sources, fnTileWalk, fnTileFreeze, false);
	State.m_PathFound = m_pfDist[botTY * m_MapWidth + botTX] < 1e17f;
	if(State.m_PathFound)
		ComputeFlowForTile(botTY, botTX, State);
}

bool CBotNet::HasLineOfSightTiles(int r1, int c1, int r2, int c2)
{
	float x1 = c1 + 0.5f, y1 = r1 + 0.5f;
	float x2 = c2 + 0.5f, y2 = r2 + 0.5f;
	float d = sqrtf((x2 - x1) * (x2 - x1) + (y2 - y1) * (y2 - y1));
	int steps = pf_max((int)(d * 3.0f), 1);
	int prevR = r1, prevC = c1;

	for(int i = 0; i <= steps; i++)
	{
		float t = (float)i / steps;
		float x = x1 + (x2 - x1) * t;
		float y = y1 + (y2 - y1) * t;
		int r = (int)floorf(y), c = (int)floorf(x);
		if(i > 0 && r == prevR && c == prevC)
			continue;
		if(!IsTileWalkable(c, r))
			return false;
		if(i > 0 && abs(r - prevR) + abs(c - prevC) == 2)
		{
			if(!IsTileWalkable(c, prevR) && !IsTileWalkable(prevC, r))
				return false;
		}
		prevR = r;
		prevC = c;
	}
	return true;
}

// =========================================================
// FLOW EXTRACTION — best direction for one tile from m_pfDist
// =========================================================

void CBotNet::ComputeFlowForTile(int r, int c, CBotNetDummy &State)
{
	State.m_PfHookTile = vec2(0, 0);

	if(!m_MapGridLoaded)
		return;
	if(r < 0 || c < 0 || r >= m_MapHeight || c >= m_MapWidth)
		return;

	int idx = r * m_MapWidth + c;
	if(m_pfDist[idx] >= 1e17f)
	{
		State.m_FlowDir = vec2(0, 0);
		return;
	}

	float currentD = m_pfDist[idx];
	float bestDist = currentD;
	float bestDX = 0, bestDY = 0;
	const int rays = 24;

	// FMM rays — walkable tiles with lower distance that are directly
	// reachable (line of sight).  A freeze tile stops the ray: the flow
	// must never point into or across freeze (the physics plan refuses
	// freeze, and the grid fallback would walk the bot straight in).
	for(int i = 0; i < rays; i++)
	{
		float angle = 2.0f * pi * i / rays;
		float rayDX = cosf(angle);
		float rayDY = sinf(angle);

		for(int step = 1; step <= 8; step++)
		{
			int tr = r + (int)roundf(rayDY * step);
			int tc = c + (int)roundf(rayDX * step);
			if(tr < 0 || tc < 0 || tr >= m_MapHeight || tc >= m_MapWidth)
				break;
			if(!IsTileWalkable(tc, tr))
				break;
			if(IsTileFreeze(tc, tr))
				break;

			int fIdx = tr * m_MapWidth + tc;
			float adjustedDist = m_pfDist[fIdx];

			if(adjustedDist < currentD && HasLineOfSightTiles(r, c, tr, tc))
			{
				if(adjustedDist < bestDist)
				{
					bestDist = adjustedDist;
					float dx = (tc + 0.5f) - (c + 0.5f);
					float dy = (tr + 0.5f) - (r + 0.5f);
					float len = sqrtf(dx * dx + dy * dy);
					if(len > 0.001f)
					{
						bestDX = dx / len;
						bestDY = dy / len;
					}
				}
			}
		}
	}

	float len = sqrtf(bestDX * bestDX + bestDY * bestDY);
	if(len > 0.001f)
		State.m_FlowDir = vec2(bestDX / len, bestDY / len);
	else
		State.m_FlowDir = vec2(0, 0);
}

void CBotNet::GetMovementFromFlow(const CBotNetDummy &State, bool &outLeft, bool &outRight, bool &outJump)
{
	outLeft = false;
	outRight = false;
	outJump = false;

	if(State.m_FlowDir.x == 0.0f && State.m_FlowDir.y == 0.0f)
		return;

	float angle = atan2f(State.m_FlowDir.y, State.m_FlowDir.x);
	float snap = roundf(angle / (pi / 4.0f)) * (pi / 4.0f);

	float snapX = cosf(snap);
	float snapY = sinf(snap);

	if(snapX > 0.5f)
		outRight = true;
	else if(snapX < -0.5f)
		outLeft = true;

	if(snapY < -0.5f)
		outJump = true;
}

// =========================================================
// DEBUG RENDERING — cached path and guidance field
// =========================================================

void CBotNet::RenderPackage(int Dummy)
{
	if(Dummy < 0 || Dummy >= MAX_DUMMIES)
		return;

	const CHelpersPlan &cache = m_aDummies[Dummy].m_HelpersPlan;
	if(!cache.IsValid() || cache.vPath.size() < 2)
		return;

	// Render the planned physics path — fixed alpha, independent of trajectory settings
	Graphics()->TextureClear();

	const ColorRGBA HelpersColor = ColorRGBA(0.2f, 1.0f, 0.4f, 1.0f);
	const float PathAlpha = 0.8f;
	const float HalfWidth = 1.5f;

	{
		std::vector<IGraphics::CFreeformItem> vQuads;
		vQuads.reserve(cache.vPath.size() - 1);

		for(size_t i = 1; i < cache.vPath.size(); i++)
		{
			vec2 p0 = cache.vPath[i - 1];
			vec2 p1 = cache.vPath[i];
			vec2 Dir = normalize(p1 - p0);
			vec2 Perp = vec2(Dir.y, -Dir.x) * HalfWidth;

			vQuads.emplace_back(
				p0.x - Perp.x, p0.y - Perp.y,
				p0.x + Perp.x, p0.y + Perp.y,
				p1.x - Perp.x, p1.y - Perp.y,
				p1.x + Perp.x, p1.y + Perp.y);
		}

		Graphics()->QuadsBegin();
		for(size_t i = 0; i < vQuads.size(); i++)
		{
			float t = (float)(i + 1) / (float)cache.vPath.size();
			float Alpha = PathAlpha * (1.0f - t * 0.7f);
			Graphics()->SetColor(HelpersColor.r, HelpersColor.g, HelpersColor.b, Alpha);
			Graphics()->QuadsDrawFreeform(&vQuads[i], 1);
		}
		Graphics()->QuadsEnd();
	}
}

void CBotNet::RenderVectorField()
{
	if(!m_MapGridLoaded)
		return;
	if(!m_pfDist)
		return;

	CGameClient *pGame = GameClient();

	// Get camera position for viewport culling
	float CamX = pGame->m_Camera.m_Center.x;
	float CamY = pGame->m_Camera.m_Center.y;
	float CamW = pGame->m_Camera.m_Zoom * Graphics()->ScreenWidth() / 2.0f;
	float CamH = pGame->m_Camera.m_Zoom * Graphics()->ScreenHeight() / 2.0f;

	int minTX = pf_max(0, (int)((CamX - CamW) / 32.0f) - 1);
	int maxTX = pf_min(m_MapWidth - 1, (int)((CamX + CamW) / 32.0f) + 1);
	int minTY = pf_max(0, (int)((CamY - CamH) / 32.0f) - 1);
	int maxTY = pf_min(m_MapHeight - 1, (int)((CamY + CamH) / 32.0f) + 1);

	// Sample every 2 tiles for performance
	int step = 2;

	Graphics()->TextureClear();
	Graphics()->LinesBegin();

	for(int ty = minTY; ty <= maxTY; ty += step)
	{
		for(int tx = minTX; tx <= maxTX; tx += step)
		{
			int idx = ty * m_MapWidth + tx;
			if(m_pfDist[idx] >= 1e17f)
				continue;
			if(!IsTileWalkable(tx, ty))
				continue;

			float currentD = m_pfDist[idx];

			// Find the neighbor with the smallest distance (gradient direction)
			float bestDx = 0, bestDy = 0;
			float bestDist = currentD;
			int dr[] = {-1, 1, 0, 0, -1, -1, 1, 1};
			int dc[] = {0, 0, -1, 1, -1, 1, -1, 1};

			for(int d = 0; d < 8; d++)
			{
				int nr = ty + dr[d];
				int nc = tx + dc[d];
				if(nr < 0 || nc < 0 || nr >= m_MapHeight || nc >= m_MapWidth)
					continue;
				int nIdx = nr * m_MapWidth + nc;
				if(m_pfDist[nIdx] < bestDist)
				{
					bestDist = m_pfDist[nIdx];
					bestDx = (float)(nc - tx);
					bestDy = (float)(nr - ty);
				}
			}

			if(bestDx == 0 && bestDy == 0)
				continue;

			float len = sqrtf(bestDx * bestDx + bestDy * bestDy);
			if(len < 0.001f)
				continue;

			bestDx /= len;
			bestDy /= len;

			float cx = tx * 32.0f + 16.0f;
			float cy = ty * 32.0f + 16.0f;
			float arrowLen = 12.0f;

			vec2 start(cx, cy);
			vec2 end(cx + bestDx * arrowLen, cy + bestDy * arrowLen);

			// Color based on distance: close to target = green, far = yellow
			float maxVisDist = 100.0f;
			float ratio = pf_min(currentD / maxVisDist, 1.0f);
			Graphics()->SetColor(1.0f, 1.0f - ratio * 0.5f, 0.0f, 0.4f);
			IGraphics::CLineItem Line(start, end);
			Graphics()->LinesDraw(&Line, 1);
		}
	}

	Graphics()->LinesEnd();
}
