/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include <antibot/antibot_data.h>

#include <base/dbg.h>
#include <base/math.h>
#include <base/mem.h>
#include <base/vmath.h>

#include <engine/map.h>
#include <engine/shared/config.h>

#include <game/collision.h>
#include <game/layers.h>
#include <game/mapitems.h>

#include <cmath>
#include <limits>
#include <utility>

namespace
{
	template<typename T>
	std::shared_ptr<std::vector<T>> CopySimulationLayer(const T *pTiles, size_t Count)
	{
		return pTiles ? std::make_shared<std::vector<T>>(pTiles, pTiles + Count) : nullptr;
	}

	template<typename T>
	void WriteSimulationLayer(std::shared_ptr<std::vector<T>> &pLayer, T *&pTiles, size_t Count)
	{
		if(!pLayer)
			pLayer = std::make_shared<std::vector<T>>(Count);
		else if(pLayer.use_count() != 1)
			pLayer = std::make_shared<std::vector<T>>(*pLayer);
		pTiles = pLayer->data();
	}

	template<typename T>
	size_t SimulationLayerMemory(const std::shared_ptr<std::vector<T>> &pLayer)
	{
		return pLayer ? sizeof(*pLayer) + pLayer->capacity() * sizeof(T) : 0;
	}

	template<typename T>
	size_t SimulationLayerMemoryComparedTo(const std::shared_ptr<std::vector<T>> &pLayer, const std::shared_ptr<std::vector<T>> &pModelLayer)
	{
		// Each shared vector has its own make_shared allocation; compare that
		// identity rather than values or a changing reference count.
		return pLayer == pModelLayer ? 0 : SimulationLayerMemory(pLayer);
	}

	size_t TeleDataMemory(const std::map<int, std::vector<vec2>> &Data)
	{
		// Tree layouts are implementation-specific. Include a sentinel and
		// aligned link/color storage rather than counting only value payloads.
		constexpr size_t NodeBytes = (sizeof(std::map<int, std::vector<vec2>>::value_type) + 5 * sizeof(void *) - 1) / sizeof(void *) * sizeof(void *);
		size_t Bytes = (Data.size() + 1) * NodeBytes;
		for(const auto &Entry : Data)
			Bytes += Entry.second.capacity() * sizeof(vec2);
		return Bytes;
	}

	const std::vector<vec2> &ReadTeleData(const std::map<int, std::vector<vec2>> &Data, int Number)
	{
		static const std::vector<vec2> s_vEmpty;
		const auto It = Data.find(Number);
		return It != Data.end() ? It->second : s_vEmpty;
	}
}

struct CCollision::SSimulationData
{
	bool m_OldTeleportHook = false;
	bool m_OldTeleportWeapons = false;
	std::shared_ptr<std::vector<CTile>> m_pTiles;
	std::shared_ptr<std::vector<CTeleTile>> m_pTele;
	std::shared_ptr<std::vector<CSpeedupTile>> m_pSpeedup;
	std::shared_ptr<std::vector<CTile>> m_pFront;
	std::shared_ptr<std::vector<CSwitchTile>> m_pSwitch;
	std::shared_ptr<std::vector<CTuneTile>> m_pTune;
	std::shared_ptr<std::vector<CDoorTile>> m_pDoor;
	struct STeleData
	{
		std::map<int, std::vector<vec2>> m_aTele[4];
	};
	std::shared_ptr<STeleData> m_pTeleData;
	// Only TAS edits allocate this lookup. Keep the original width, height
	// and row-major indices; append one slot per simultaneous outside edit.
	struct SOutside
	{
		std::map<std::pair<int, int>, int> m_Indices; // (Y, X), also tele output order
		std::vector<vec2> m_vCenters;
		std::vector<int> m_vFree;

		size_t MemoryUsage() const
		{
			return sizeof(*this) + (m_Indices.size() + 1) * (sizeof(decltype(m_Indices)::value_type) + 4 * sizeof(void *)) +
			       m_vCenters.capacity() * sizeof(vec2) + m_vFree.capacity() * sizeof(int);
		}
	};
	std::shared_ptr<SOutside> m_pOutside;

	SOutside &WriteOutside()
	{
		if(!m_pOutside)
			m_pOutside = std::make_shared<SOutside>();
		else if(m_pOutside.use_count() != 1)
			m_pOutside = std::make_shared<SOutside>(*m_pOutside);
		return *m_pOutside;
	}
};

bool CCollision::HasOutsideTiles() const
{
	return m_pSimulationData && m_pSimulationData->m_pOutside && !m_pSimulationData->m_pOutside->m_Indices.empty();
}

size_t CCollision::LayerSize() const
{
	return m_pSimulationData->m_pTiles->size();
}

bool CCollision::CanPlaceTasTile(vec2 Origin) const
{
	// GameLayerClipped tests the centre with truncating division by 32.
	// Thus the first usable negative centre is -201 * 32 + 16.
	return m_pSimulationData && Origin.x >= -201 * 32 && Origin.y >= -201 * 32 &&
	       Origin.x < (m_Width + 201.0f) * 32 && Origin.y < (m_Height + 201.0f) * 32;
}

int CCollision::AddTasOutsideTile(vec2 Origin)
{
	if(!CanPlaceTasTile(Origin))
		return -1;
	const int X = (int)std::floor(Origin.x / 32);
	const int Y = (int)std::floor(Origin.y / 32);
	if(X >= 0 && X < m_Width && Y >= 0 && Y < m_Height)
		return -1;
	auto &Data = *m_pSimulationData;
	auto &Outside = Data.WriteOutside();
	const auto Key = std::make_pair(Y, X);
	if(Outside.m_Indices.count(Key) || LayerSize() >= std::numeric_limits<int>::max())
		return -1;
	int Index = (int)LayerSize();
	if(!Outside.m_vFree.empty())
	{
		Index = Outside.m_vFree.back();
		Outside.m_vFree.pop_back();
	}
	else
		Outside.m_vCenters.emplace_back();
	Outside.m_Indices.emplace(Key, Index);
	Outside.m_vCenters[Index - m_Width * m_Height] = vec2(X * 32.0f + 16, Y * 32.0f + 16);

	// A placed outside tile is a new cell, not a stack containing the
	// repeated border's walls, freeze, switches or teleporters underneath.
	const auto ClearSlot = [Index](auto &pLayer, auto *&pTiles) {
		if(!pLayer)
			return;
		WriteSimulationLayer(pLayer, pTiles, 0);
		if(pLayer->size() == (size_t)Index)
			pLayer->emplace_back();
		pTiles = pLayer->data();
		pTiles[Index] = {};
	};
	ClearSlot(Data.m_pTiles, m_pTiles);
	ClearSlot(Data.m_pFront, m_pFront);
	ClearSlot(Data.m_pDoor, m_pDoor);
	ClearSlot(Data.m_pSwitch, m_pSwitch);
	ClearSlot(Data.m_pTele, m_pTele);
	ClearSlot(Data.m_pSpeedup, m_pSpeedup);
	ClearSlot(Data.m_pTune, m_pTune);
	return Index;
}

void CCollision::RemoveTasOutsideTile(vec2 Origin)
{
	if(!HasOutsideTiles() || !CanPlaceTasTile(Origin))
		return;
	auto &Outside = m_pSimulationData->WriteOutside();
	const auto It = Outside.m_Indices.find({(int)std::floor(Origin.y / 32), (int)std::floor(Origin.x / 32)});
	if(It == Outside.m_Indices.end())
		return;
	const int Index = It->second;
	Outside.m_vFree.push_back(Index);
	Outside.m_Indices.erase(It);
	if(m_pTele && m_pTele[Index].m_Type)
		RebuildTeleData();
}

int CCollision::OutsideIndex(int TileX, int TileY) const
{
	if(HasOutsideTiles())
	{
		const auto &Indices = m_pSimulationData->m_pOutside->m_Indices;
		const auto It = Indices.find({TileY, TileX});
		if(It != Indices.end())
			return It->second;
	}
	return std::clamp(TileY, 0, m_Height - 1) * m_Width + std::clamp(TileX, 0, m_Width - 1);
}

inline int CCollision::MapIndexAt(int X, int Y) const
{
	if(X >= 0 && Y >= 0 && X / 32 < m_Width && Y / 32 < m_Height)
		return Y / 32 * m_Width + X / 32;
	// Floor division also distinguishes [-32,-1] from the edge tile.
	const auto Tile = [](int P) { return P < 0 ? (P + 1) / 32 - 1 : P / 32; };
	return OutsideIndex(Tile(X), Tile(Y));
}

inline int CCollision::MapIndexAt(vec2 Pos) const
{
	if(HasOutsideTiles())
		return MapIndexAt((int)std::floor(Pos.x), (int)std::floor(Pos.y));
	return std::clamp((int)Pos.y / 32, 0, m_Height - 1) * m_Width + std::clamp((int)Pos.x / 32, 0, m_Width - 1);
}

vec2 ClampVel(int MoveRestriction, vec2 Vel)
{
	if(Vel.x > 0 && (MoveRestriction & CANTMOVE_RIGHT))
	{
		Vel.x = 0;
	}
	if(Vel.x < 0 && (MoveRestriction & CANTMOVE_LEFT))
	{
		Vel.x = 0;
	}
	if(Vel.y > 0 && (MoveRestriction & CANTMOVE_DOWN))
	{
		Vel.y = 0;
	}
	if(Vel.y < 0 && (MoveRestriction & CANTMOVE_UP))
	{
		Vel.y = 0;
	}
	return Vel;
}

CCollision::CCollision()
{
	m_pDoor = nullptr;
	Unload();
}

CCollision::~CCollision()
{
	Unload();
}

bool CCollision::CopyForSimulation(const CCollision &From)
{
	if(&From == this)
		return m_pSimulationData != nullptr;
	if(From.m_Width <= 0 || From.m_Height <= 0 || !From.m_pTiles ||
		static_cast<size_t>(From.m_Width) > std::numeric_limits<size_t>::max() / static_cast<size_t>(From.m_Height))
		return false;

	const size_t Count = static_cast<size_t>(From.m_Width) * From.m_Height;
	auto pData = std::make_unique<SSimulationData>();
	if(From.m_pSimulationData)
		*pData = *From.m_pSimulationData;
	else
	{
		// Live roots are captured on the main thread. Worker checkpoints and
		// restores inherit these flags above without reading the global config.
		pData->m_OldTeleportHook = g_Config.m_SvOldTeleportHook != 0;
		pData->m_OldTeleportWeapons = g_Config.m_SvOldTeleportWeapons != 0;
		pData->m_pTiles = CopySimulationLayer(From.m_pTiles, Count);
		pData->m_pTele = CopySimulationLayer(From.m_pTele, Count);
		pData->m_pSpeedup = CopySimulationLayer(From.m_pSpeedup, Count);
		pData->m_pFront = CopySimulationLayer(From.m_pFront, Count);
		pData->m_pSwitch = CopySimulationLayer(From.m_pSwitch, Count);
		pData->m_pTune = CopySimulationLayer(From.m_pTune, Count);
		pData->m_pDoor = CopySimulationLayer(From.m_pDoor, Count);
		pData->m_pTeleData = std::make_shared<SSimulationData::STeleData>();
		for(int Type = 0; Type < 4; ++Type)
			pData->m_pTeleData->m_aTele[Type] = From.TeleData(Type);
	}

	Unload();
	m_pSimulationData = std::move(pData);
	m_Width = From.m_Width;
	m_Height = From.m_Height;
	m_HighestSwitchNumber = From.m_HighestSwitchNumber;
	m_HasHookTeleIns = From.m_HasHookTeleIns;
	m_pTiles = m_pSimulationData->m_pTiles->data();
	m_pTele = m_pSimulationData->m_pTele ? m_pSimulationData->m_pTele->data() : nullptr;
	m_pSpeedup = m_pSimulationData->m_pSpeedup ? m_pSimulationData->m_pSpeedup->data() : nullptr;
	m_pFront = m_pSimulationData->m_pFront ? m_pSimulationData->m_pFront->data() : nullptr;
	m_pSwitch = m_pSimulationData->m_pSwitch ? m_pSimulationData->m_pSwitch->data() : nullptr;
	m_pTune = m_pSimulationData->m_pTune ? m_pSimulationData->m_pTune->data() : nullptr;
	m_pDoor = m_pSimulationData->m_pDoor ? m_pSimulationData->m_pDoor->data() : nullptr;
	return true;
}

size_t CCollision::SimulationMemoryUsage(bool IncludeShared) const
{
	size_t Bytes = sizeof(*this) + TeleDataMemory(m_TeleIns) + TeleDataMemory(m_TeleOuts) + TeleDataMemory(m_TeleCheckOuts) + TeleDataMemory(m_TeleOthers);
	if(m_pSimulationData)
	{
		const auto &Data = *m_pSimulationData;
		Bytes += sizeof(Data);
		if(IncludeShared)
		{
			Bytes += SimulationLayerMemory(Data.m_pTiles) + SimulationLayerMemory(Data.m_pTele) + SimulationLayerMemory(Data.m_pSpeedup) + SimulationLayerMemory(Data.m_pFront) + SimulationLayerMemory(Data.m_pSwitch) + SimulationLayerMemory(Data.m_pTune) + SimulationLayerMemory(Data.m_pDoor);
			Bytes += sizeof(*Data.m_pTeleData);
			if(Data.m_pOutside)
				Bytes += Data.m_pOutside->MemoryUsage();
			for(const auto &Tele : Data.m_pTeleData->m_aTele)
				Bytes += TeleDataMemory(Tele);
		}
	}
	return Bytes;
}

size_t CCollision::SimulationMemoryUsageComparedTo(const CCollision &Model) const
{
	if(!m_pSimulationData || !Model.m_pSimulationData)
		return SimulationMemoryUsage();
	const auto &Data = *m_pSimulationData;
	const auto &ModelData = *Model.m_pSimulationData;
	size_t Bytes = SimulationMemoryUsage(false);
	Bytes += SimulationLayerMemoryComparedTo(Data.m_pTiles, ModelData.m_pTiles);
	Bytes += SimulationLayerMemoryComparedTo(Data.m_pTele, ModelData.m_pTele);
	Bytes += SimulationLayerMemoryComparedTo(Data.m_pSpeedup, ModelData.m_pSpeedup);
	Bytes += SimulationLayerMemoryComparedTo(Data.m_pFront, ModelData.m_pFront);
	Bytes += SimulationLayerMemoryComparedTo(Data.m_pSwitch, ModelData.m_pSwitch);
	Bytes += SimulationLayerMemoryComparedTo(Data.m_pTune, ModelData.m_pTune);
	Bytes += SimulationLayerMemoryComparedTo(Data.m_pDoor, ModelData.m_pDoor);
	if(Data.m_pOutside && Data.m_pOutside != ModelData.m_pOutside)
		Bytes += Data.m_pOutside->MemoryUsage();
	if(Data.m_pTeleData != ModelData.m_pTeleData)
	{
		Bytes += sizeof(*Data.m_pTeleData);
		for(const auto &Tele : Data.m_pTeleData->m_aTele)
			Bytes += TeleDataMemory(Tele);
	}
	return Bytes;
}

const std::map<int, std::vector<vec2>> &CCollision::TeleData(int Type) const
{
	if(m_pSimulationData)
		return m_pSimulationData->m_pTeleData->m_aTele[Type];
	switch(Type)
	{
	case 0: return m_TeleIns;
	case 1: return m_TeleOuts;
	case 2: return m_TeleCheckOuts;
	default: return m_TeleOthers;
	}
}

std::map<int, std::vector<vec2>> &CCollision::MutableTeleData(int Type)
{
	if(m_pSimulationData)
	{
		auto &pData = m_pSimulationData->m_pTeleData;
		if(pData.use_count() != 1)
			pData = std::make_shared<SSimulationData::STeleData>(*pData);
		return pData->m_aTele[Type];
	}
	switch(Type)
	{
	case 0: return m_TeleIns;
	case 1: return m_TeleOuts;
	case 2: return m_TeleCheckOuts;
	default: return m_TeleOthers;
	}
}

const std::vector<vec2> &CCollision::TeleIns(int Number)
{
	return m_pSimulationData ? ReadTeleData(TeleData(0), Number) : m_TeleIns[Number];
}

const std::vector<vec2> &CCollision::TeleOuts(int Number)
{
	return m_pSimulationData ? ReadTeleData(TeleData(1), Number) : m_TeleOuts[Number];
}

const std::vector<vec2> &CCollision::TeleCheckOuts(int Number)
{
	return m_pSimulationData ? ReadTeleData(TeleData(2), Number) : m_TeleCheckOuts[Number];
}

const std::vector<vec2> &CCollision::TeleOthers(int Number)
{
	return m_pSimulationData ? ReadTeleData(TeleData(3), Number) : m_TeleOthers[Number];
}

bool CCollision::OldTeleportHook() const
{
	return m_pSimulationData ? m_pSimulationData->m_OldTeleportHook : g_Config.m_SvOldTeleportHook != 0;
}

bool CCollision::OldTeleportWeapons() const
{
	return m_pSimulationData ? m_pSimulationData->m_OldTeleportWeapons : g_Config.m_SvOldTeleportWeapons != 0;
}

void CCollision::Init(class CLayers *pLayers)
{
	Unload();

	m_pLayers = pLayers;
	m_Width = m_pLayers->GameLayer()->m_Width;
	m_Height = m_pLayers->GameLayer()->m_Height;
	m_pTiles = static_cast<CTile *>(m_pLayers->Map()->GetData(m_pLayers->GameLayer()->m_Data));
	m_HasHookTeleIns = false;

	if(m_pLayers->TeleLayer())
	{
		m_pTele = static_cast<CTeleTile *>(m_pLayers->Map()->GetData(m_pLayers->TeleLayer()->m_Tele));
	}

	if(m_pLayers->SpeedupLayer())
	{
		m_pSpeedup = static_cast<CSpeedupTile *>(m_pLayers->Map()->GetData(m_pLayers->SpeedupLayer()->m_Speedup));
	}

	if(m_pLayers->SwitchLayer())
	{
		m_pSwitch = static_cast<CSwitchTile *>(m_pLayers->Map()->GetData(m_pLayers->SwitchLayer()->m_Switch));
		m_pDoor = new CDoorTile[m_Width * m_Height];
		mem_zero(m_pDoor, (size_t)m_Width * m_Height * sizeof(CDoorTile));
	}

	if(m_pLayers->TuneLayer())
	{
		m_pTune = static_cast<CTuneTile *>(m_pLayers->Map()->GetData(m_pLayers->TuneLayer()->m_Tune));
	}

	if(m_pLayers->FrontLayer())
	{
		m_pFront = static_cast<CTile *>(m_pLayers->Map()->GetData(m_pLayers->FrontLayer()->m_Front));
	}

	if(m_pSwitch)
	{
		for(int i = 0; i < m_Width * m_Height; i++)
		{
			if(m_pSwitch[i].m_Number > m_HighestSwitchNumber)
			{
				m_HighestSwitchNumber = m_pSwitch[i].m_Number;
			}

			m_pDoor[i].m_Number = m_pSwitch[i].m_Number;

			const unsigned char Index = m_pSwitch[i].m_Type;
			if(Index <= TILE_NPH_ENABLE)
			{
				if((Index >= TILE_JUMP && Index <= TILE_SUBTRACT_TIME) ||
					Index == TILE_ALLOW_TELE_GUN ||
					Index == TILE_ALLOW_BLUE_TELE_GUN)
				{
					m_pSwitch[i].m_Type = Index;
				}
				else
				{
					m_pSwitch[i].m_Type = 0;
				}
			}
		}
	}

	if(m_pTele)
	{
		for(int i = 0; i < m_Width * m_Height; i++)
		{
			const unsigned char Number = m_pTele[i].m_Number;
			const unsigned char Type = m_pTele[i].m_Type;
			if(Number && Type)
			{
				const vec2 TelePos = vec2(i % m_Width * 32.0f + 16.0f, i / m_Width * 32.0f + 16.0f);
				if(Type == TILE_TELEIN)
				{
					m_TeleIns[Number - 1].push_back(TelePos);
				}
				else if(Type == TILE_TELEOUT)
				{
					m_TeleOuts[Number - 1].push_back(TelePos);
				}
				else if(Type == TILE_TELECHECKOUT)
				{
					m_TeleCheckOuts[Number - 1].push_back(TelePos);
				}
				else
				{
					m_TeleOthers[Number - 1].push_back(TelePos);
					if(Type == TILE_TELEINHOOK)
						m_HasHookTeleIns = true;
				}
			}
		}
	}
}

void CCollision::RebuildTeleData()
{
	auto &TeleIns = MutableTeleData(0);
	auto &TeleOuts = MutableTeleData(1);
	auto &TeleCheckOuts = MutableTeleData(2);
	auto &TeleOthers = MutableTeleData(3);
	TeleIns.clear();
	TeleOuts.clear();
	TeleCheckOuts.clear();
	TeleOthers.clear();
	m_HasHookTeleIns = false;
	if(!m_pTele)
		return;
	const auto AddTele = [&](int i) {
		const unsigned char Number = m_pTele[i].m_Number;
		const unsigned char Type = m_pTele[i].m_Type;
		if(Number && Type)
		{
			const vec2 TelePos = GetPos(i);
			if(Type == TILE_TELEIN)
			{
				TeleIns[Number - 1].push_back(TelePos);
			}
			else if(Type == TILE_TELEOUT)
			{
				TeleOuts[Number - 1].push_back(TelePos);
			}
			else if(Type == TILE_TELECHECKOUT)
			{
				TeleCheckOuts[Number - 1].push_back(TelePos);
			}
			else
			{
				TeleOthers[Number - 1].push_back(TelePos);
				if(Type == TILE_TELEINHOOK)
					m_HasHookTeleIns = true;
			}
		}
	};
	for(int i = 0; i < m_Width * m_Height; ++i)
		AddTele(i);
	if(HasOutsideTiles())
		for(const auto &Entry : m_pSimulationData->m_pOutside->m_Indices)
			AddTele(Entry.second);
}

void CCollision::Unload()
{
	m_pTiles = nullptr;
	m_Width = 0;
	m_Height = 0;
	m_pLayers = nullptr;

	m_HighestSwitchNumber = 0;

	m_TeleIns.clear();
	m_TeleOuts.clear();
	m_TeleCheckOuts.clear();
	m_TeleOthers.clear();

	m_pTele = nullptr;
	delete[] m_pTeleFallback;
	m_pTeleFallback = nullptr;
	m_pSpeedup = nullptr;
	delete[] m_pSpeedupFallback;
	m_pSpeedupFallback = nullptr;
	m_pFront = nullptr;
	m_pSwitch = nullptr;
	m_pTune = nullptr;
	if(!m_pSimulationData)
		delete[] m_pDoor;
	m_pDoor = nullptr;
	m_pSimulationData.reset();
	m_HasHookTeleIns = false;
}

void CCollision::FillAntibot(CAntibotMapData *pMapData) const
{
	pMapData->m_Width = m_Width;
	pMapData->m_Height = m_Height;
	pMapData->m_pTiles = (unsigned char *)malloc((size_t)m_Width * m_Height);
	for(int i = 0; i < m_Width * m_Height; i++)
	{
		pMapData->m_pTiles[i] = 0;
		if(m_pTiles[i].m_Index >= TILE_SOLID && m_pTiles[i].m_Index <= TILE_NOLASER)
		{
			pMapData->m_pTiles[i] = m_pTiles[i].m_Index;
		}
	}
}

enum
{
	MR_DIR_HERE = 0,
	MR_DIR_RIGHT,
	MR_DIR_DOWN,
	MR_DIR_LEFT,
	MR_DIR_UP,
	NUM_MR_DIRS
};

static int GetMoveRestrictionsRaw(int Direction, int Tile, int Flags)
{
	Flags = Flags & (TILEFLAG_XFLIP | TILEFLAG_YFLIP | TILEFLAG_ROTATE);
	switch(Tile)
	{
	case TILE_STOP:
		switch(Flags)
		{
		case ROTATION_0: return CANTMOVE_DOWN;
		case ROTATION_90: return CANTMOVE_LEFT;
		case ROTATION_180: return CANTMOVE_UP;
		case ROTATION_270: return CANTMOVE_RIGHT;

		case static_cast<int>(TILEFLAG_YFLIP) ^ static_cast<int>(ROTATION_0): return CANTMOVE_UP;
		case static_cast<int>(TILEFLAG_YFLIP) ^ static_cast<int>(ROTATION_90): return CANTMOVE_RIGHT;
		case static_cast<int>(TILEFLAG_YFLIP) ^ static_cast<int>(ROTATION_180): return CANTMOVE_DOWN;
		case static_cast<int>(TILEFLAG_YFLIP) ^ static_cast<int>(ROTATION_270): return CANTMOVE_LEFT;
		}
		break;
	case TILE_STOPS:
		switch(Flags)
		{
		case ROTATION_0:
		case ROTATION_180:
		case static_cast<int>(TILEFLAG_YFLIP) ^ static_cast<int>(ROTATION_0):
		case static_cast<int>(TILEFLAG_YFLIP) ^ static_cast<int>(ROTATION_180):
			return CANTMOVE_DOWN | CANTMOVE_UP;
		case ROTATION_90:
		case ROTATION_270:
		case static_cast<int>(TILEFLAG_YFLIP) ^ static_cast<int>(ROTATION_90):
		case static_cast<int>(TILEFLAG_YFLIP) ^ static_cast<int>(ROTATION_270):
			return CANTMOVE_LEFT | CANTMOVE_RIGHT;
		}
		break;
	case TILE_STOPA:
		return CANTMOVE_LEFT | CANTMOVE_RIGHT | CANTMOVE_UP | CANTMOVE_DOWN;
	}
	return 0;
}

static int GetMoveRestrictionsMask(int Direction)
{
	switch(Direction)
	{
	case MR_DIR_HERE: return 0;
	case MR_DIR_RIGHT: return CANTMOVE_RIGHT;
	case MR_DIR_DOWN: return CANTMOVE_DOWN;
	case MR_DIR_LEFT: return CANTMOVE_LEFT;
	case MR_DIR_UP: return CANTMOVE_UP;
	default: dbg_assert_failed("Invalid Direction: %d", Direction);
	}
}

static int GetMoveRestrictions(int Direction, int Tile, int Flags)
{
	int Result = GetMoveRestrictionsRaw(Direction, Tile, Flags);
	// Generally, stoppers only have an effect if they block us from moving
	// *onto* them. The one exception is one-way blockers, they can also
	// block us from moving if we're on top of them.
	if(Direction == MR_DIR_HERE && Tile == TILE_STOP)
	{
		return Result;
	}
	return Result & GetMoveRestrictionsMask(Direction);
}

int CCollision::GetMoveRestrictions(CALLBACK_SWITCHACTIVE pfnSwitchActive, void *pUser, vec2 Pos, float Distance, int OverrideCenterTileIndex) const
{
	static const vec2 DIRECTIONS[NUM_MR_DIRS] =
		{
			vec2(0, 0),
			vec2(1, 0),
			vec2(0, 1),
			vec2(-1, 0),
			vec2(0, -1)};
	dbg_assert(0.0f <= Distance && Distance <= 32.0f, "Invalid Distance: %f", Distance);
	int Restrictions = 0;
	for(int d = 0; d < NUM_MR_DIRS; d++)
	{
		vec2 ModPos = Pos + DIRECTIONS[d] * Distance;
		int ModMapIndex = GetPureMapIndex(ModPos);
		if(d == MR_DIR_HERE && OverrideCenterTileIndex >= 0)
		{
			ModMapIndex = OverrideCenterTileIndex;
		}
		for(int Front = 0; Front < 2; Front++)
		{
			int Tile;
			int Flags;
			if(!Front)
			{
				Tile = GetTileIndex(ModMapIndex);
				Flags = GetTileFlags(ModMapIndex);
			}
			else
			{
				Tile = GetFrontTileIndex(ModMapIndex);
				Flags = GetFrontTileFlags(ModMapIndex);
			}
			Restrictions |= ::GetMoveRestrictions(d, Tile, Flags);
		}
		if(pfnSwitchActive)
		{
			CDoorTile DoorTile;
			GetDoorTile(ModMapIndex, &DoorTile);
			if((int)DoorTile.m_Number <= m_HighestSwitchNumber &&
				pfnSwitchActive(DoorTile.m_Number, pUser))
			{
				Restrictions |= ::GetMoveRestrictions(d, DoorTile.m_Index, DoorTile.m_Flags);
			}
		}
	}
	return Restrictions;
}

int CCollision::GetTile(int x, int y) const
{
	if(!m_pTiles)
		return 0;

	const int Index = MapIndexAt(x, y);

	if(m_pTiles[Index].m_Index >= TILE_SOLID && m_pTiles[Index].m_Index <= TILE_NOLASER)
		return m_pTiles[Index].m_Index;
	return 0;
}

// TODO: rewrite this smarter!
int CCollision::IntersectLine(vec2 Pos0, vec2 Pos1, vec2 *pOutCollision, vec2 *pOutBeforeCollision) const
{
	float Distance = distance(Pos0, Pos1);
	int End(Distance + 1);
	vec2 Last = Pos0;
	for(int i = 0; i <= End; i++)
	{
		float a = i / (float)End;
		vec2 Pos = mix(Pos0, Pos1, a);
		// Temporary position for checking collision
		int ix = round_to_int(Pos.x);
		int iy = round_to_int(Pos.y);

		if(CheckPoint(ix, iy))
		{
			if(pOutCollision)
				*pOutCollision = Pos;
			if(pOutBeforeCollision)
				*pOutBeforeCollision = Last;
			return GetCollisionAt(ix, iy);
		}

		Last = Pos;
	}
	if(pOutCollision)
		*pOutCollision = Pos1;
	if(pOutBeforeCollision)
		*pOutBeforeCollision = Pos1;
	return 0;
}

int CCollision::IntersectLineTeleHook(vec2 Pos0, vec2 Pos1, vec2 *pOutCollision, vec2 *pOutBeforeCollision, int *pTeleNr) const
{
	float Distance = distance(Pos0, Pos1);
	int End(Distance + 1);
	vec2 Last = Pos0;
	int dx = 0, dy = 0; // Offset for checking the "through" tile
	ThroughOffset(Pos0, Pos1, &dx, &dy);
	for(int i = 0; i <= End; i++)
	{
		float a = i / (float)End;
		vec2 Pos = mix(Pos0, Pos1, a);
		// Temporary position for checking collision
		int ix = round_to_int(Pos.x);
		int iy = round_to_int(Pos.y);

		int Index = GetPureMapIndex(Pos);
		if(pTeleNr)
		{
			if(OldTeleportHook())
				*pTeleNr = IsTeleport(Index);
			else
				*pTeleNr = IsTeleportHook(Index);
		}
		if(pTeleNr && *pTeleNr)
		{
			if(pOutCollision)
				*pOutCollision = Pos;
			if(pOutBeforeCollision)
				*pOutBeforeCollision = Last;
			return TILE_TELEINHOOK;
		}

		int Hit = 0;
		if(CheckPoint(ix, iy))
		{
			if(!IsThrough(ix, iy, dx, dy, Pos0, Pos1))
				Hit = GetCollisionAt(ix, iy);
		}
		else if(IsHookBlocker(ix, iy, Pos0, Pos1))
		{
			Hit = TILE_NOHOOK;
		}
		if(Hit)
		{
			if(pOutCollision)
				*pOutCollision = Pos;
			if(pOutBeforeCollision)
				*pOutBeforeCollision = Last;
			return Hit;
		}

		Last = Pos;
	}
	if(pOutCollision)
		*pOutCollision = Pos1;
	if(pOutBeforeCollision)
		*pOutBeforeCollision = Pos1;
	return 0;
}

int CCollision::IntersectLineTeleHookFast(vec2 Pos0, vec2 Pos1, vec2 *pOutCollision, vec2 *pOutBeforeCollision, int *pTeleNr) const
{
	// The tile-jump search below needs a non-empty map for its clamped tile
	// coordinates. Keep the engine tracer's behavior for an uninitialized map.
	if(m_Width <= 0 || m_Height <= 0 || HasOutsideTiles())
		return IntersectLineTeleHook(Pos0, Pos1, pOutCollision, pOutBeforeCollision, pTeleNr);

	const float Distance = distance(Pos0, Pos1);
	const int End = Distance + 1;
	int dx = 0, dy = 0;
	ThroughOffset(Pos0, Pos1, &dx, &dy);
	const auto Sample = [&](int i) {
		return mix(Pos0, Pos1, i / (float)End);
	};
	const auto TileXAt = [&](int i) {
		return std::clamp(round_to_int(Sample(i).x) / 32, 0, m_Width - 1);
	};
	const auto TileYAt = [&](int i) {
		return std::clamp(round_to_int(Sample(i).y) / 32, 0, m_Height - 1);
	};
	int i = 0;
	while(i <= End)
	{
		const vec2 Pos = Sample(i);
		const vec2 Before = i > 0 ? Sample(i - 1) : Pos0;
		const int ix = round_to_int(Pos.x);
		const int iy = round_to_int(Pos.y);
		const int Index = GetPureMapIndex(Pos);
		if(pTeleNr)
		{
			if(OldTeleportHook())
				*pTeleNr = IsTeleport(Index);
			else
				*pTeleNr = IsTeleportHook(Index);
		}
		if(pTeleNr && *pTeleNr)
		{
			if(pOutCollision)
				*pOutCollision = Pos;
			if(pOutBeforeCollision)
				*pOutBeforeCollision = Before;
			return TILE_TELEINHOOK;
		}

		int Hit = 0;
		if(CheckPoint(ix, iy))
		{
			if(!IsThrough(ix, iy, dx, dy, Pos0, Pos1))
				Hit = GetCollisionAt(ix, iy);
		}
		else if(IsHookBlocker(ix, iy, Pos0, Pos1))
			Hit = TILE_NOHOOK;
		if(Hit)
		{
			if(pOutCollision)
				*pOutCollision = Pos;
			if(pOutBeforeCollision)
				*pOutBeforeCollision = Before;
			return Hit;
		}

		const auto FirstDifferentTile = [&](const auto &TileAt, int CurrentTile) {
			int Low = i + 1;
			int High = End + 1;
			if(Low > End || TileAt(End) == CurrentTile)
				return End + 1;
			while(Low < High)
			{
				const int Mid = Low + (High - Low) / 2;
				if(Mid <= End && TileAt(Mid) != CurrentTile)
					High = Mid;
				else
					Low = Mid + 1;
			}
			return Low;
		};
		const int NextX = FirstDifferentTile(TileXAt, TileXAt(i));
		const int NextY = FirstDifferentTile(TileYAt, TileYAt(i));
		i = std::min(NextX, NextY);
	}
	if(pOutCollision)
		*pOutCollision = Pos1;
	if(pOutBeforeCollision)
		*pOutBeforeCollision = Pos1;
	return 0;
}

int CCollision::IntersectLineTeleWeapon(vec2 Pos0, vec2 Pos1, vec2 *pOutCollision, vec2 *pOutBeforeCollision, int *pTeleNr) const
{
	float Distance = distance(Pos0, Pos1);
	int End(Distance + 1);
	vec2 Last = Pos0;
	for(int i = 0; i <= End; i++)
	{
		float a = i / (float)End;
		vec2 Pos = mix(Pos0, Pos1, a);
		// Temporary position for checking collision
		int ix = round_to_int(Pos.x);
		int iy = round_to_int(Pos.y);

		int Index = GetPureMapIndex(Pos);
		if(pTeleNr)
		{
			if(OldTeleportWeapons())
				*pTeleNr = IsTeleport(Index);
			else
				*pTeleNr = IsTeleportWeapon(Index);
		}
		if(pTeleNr && *pTeleNr)
		{
			if(pOutCollision)
				*pOutCollision = Pos;
			if(pOutBeforeCollision)
				*pOutBeforeCollision = Last;
			return TILE_TELEINWEAPON;
		}

		if(CheckPoint(ix, iy))
		{
			if(pOutCollision)
				*pOutCollision = Pos;
			if(pOutBeforeCollision)
				*pOutBeforeCollision = Last;
			return GetCollisionAt(ix, iy);
		}

		Last = Pos;
	}
	if(pOutCollision)
		*pOutCollision = Pos1;
	if(pOutBeforeCollision)
		*pOutBeforeCollision = Pos1;
	return 0;
}

// TODO: OPT: rewrite this smarter!
void CCollision::MovePoint(vec2 *pInoutPos, vec2 *pInoutVel, float Elasticity, int *pBounces) const
{
	if(pBounces)
		*pBounces = 0;

	vec2 Pos = *pInoutPos;
	vec2 Vel = *pInoutVel;
	if(CheckPoint(Pos + Vel))
	{
		int Affected = 0;
		if(CheckPoint(Pos.x + Vel.x, Pos.y))
		{
			pInoutVel->x *= -Elasticity;
			if(pBounces)
				(*pBounces)++;
			Affected++;
		}

		if(CheckPoint(Pos.x, Pos.y + Vel.y))
		{
			pInoutVel->y *= -Elasticity;
			if(pBounces)
				(*pBounces)++;
			Affected++;
		}

		if(Affected == 0)
		{
			pInoutVel->x *= -Elasticity;
			pInoutVel->y *= -Elasticity;
		}
	}
	else
	{
		*pInoutPos = Pos + Vel;
	}
}

bool CCollision::TestBox(vec2 Pos, vec2 Size) const
{
	Size *= 0.5f;
	if(CheckPoint(Pos.x - Size.x, Pos.y - Size.y))
		return true;
	if(CheckPoint(Pos.x + Size.x, Pos.y - Size.y))
		return true;
	if(CheckPoint(Pos.x - Size.x, Pos.y + Size.y))
		return true;
	if(CheckPoint(Pos.x + Size.x, Pos.y + Size.y))
		return true;
	return false;
}

bool CCollision::IsOnGround(vec2 Pos, float Size) const
{
	if(CheckPoint(Pos.x + Size / 2, Pos.y + Size / 2 + 5))
		return true;
	if(CheckPoint(Pos.x - Size / 2, Pos.y + Size / 2 + 5))
		return true;

	return false;
}

void CCollision::MoveBox(vec2 *pInoutPos, vec2 *pInoutVel, vec2 Size, vec2 Elasticity, bool *pGrounded) const
{
	// do the move
	vec2 Pos = *pInoutPos;
	vec2 Vel = *pInoutVel;

	float Distance = length(Vel);
	int Max = (int)Distance;

	if(Distance > 0.00001f)
	{
		float Fraction = 1.0f / (float)(Max + 1);
		float ElasticityX = std::clamp(Elasticity.x, -1.0f, 1.0f);
		float ElasticityY = std::clamp(Elasticity.y, -1.0f, 1.0f);

		for(int i = 0; i <= Max; i++)
		{
			// Early break as optimization to stop checking for collisions for
			// large distances after the obstacles we have already hit reduced
			// our speed to exactly 0.
			if(Vel == vec2(0, 0))
			{
				break;
			}

			vec2 NewPos = Pos + Vel * Fraction; // TODO: this row is not nice

			// Fraction can be very small and thus the calculation has no effect, no
			// reason to continue calculating.
			if(NewPos == Pos)
			{
				break;
			}

			if(TestBox(vec2(NewPos.x, NewPos.y), Size))
			{
				int Hits = 0;

				if(TestBox(vec2(Pos.x, NewPos.y), Size))
				{
					if(pGrounded && ElasticityY > 0 && Vel.y > 0)
						*pGrounded = true;
					NewPos.y = Pos.y;
					Vel.y *= -ElasticityY;
					Hits++;
				}

				if(TestBox(vec2(NewPos.x, Pos.y), Size))
				{
					NewPos.x = Pos.x;
					Vel.x *= -ElasticityX;
					Hits++;
				}

				// neither of the tests got a collision.
				// this is a real _corner case_!
				if(Hits == 0)
				{
					if(pGrounded && ElasticityY > 0 && Vel.y > 0)
						*pGrounded = true;
					NewPos.y = Pos.y;
					Vel.y *= -ElasticityY;
					NewPos.x = Pos.x;
					Vel.x *= -ElasticityX;
				}
			}

			Pos = NewPos;
		}
	}

	*pInoutPos = Pos;
	*pInoutVel = Vel;
}

// DDRace

int CCollision::IsSolid(int x, int y) const
{
	const int Index = GetTile(x, y);
	return Index == TILE_SOLID || Index == TILE_NOHOOK;
}

bool CCollision::IsThrough(int x, int y, int OffsetX, int OffsetY, vec2 Pos0, vec2 Pos1) const
{
	const int Index = GetPureMapIndex(x, y);
	if(m_pFront && (m_pFront[Index].m_Index == TILE_THROUGH_ALL || m_pFront[Index].m_Index == TILE_THROUGH_CUT))
		return true;
	if(m_pFront && m_pFront[Index].m_Index == TILE_THROUGH_DIR && ((m_pFront[Index].m_Flags == ROTATION_0 && Pos0.y > Pos1.y) || (m_pFront[Index].m_Flags == ROTATION_90 && Pos0.x < Pos1.x) || (m_pFront[Index].m_Flags == ROTATION_180 && Pos0.y < Pos1.y) || (m_pFront[Index].m_Flags == ROTATION_270 && Pos0.x > Pos1.x)))
		return true;
	const int OffsetIndex = GetPureMapIndex(x + OffsetX, y + OffsetY);
	return m_pTiles[OffsetIndex].m_Index == TILE_THROUGH || (m_pFront && m_pFront[OffsetIndex].m_Index == TILE_THROUGH);
}

bool CCollision::IsHookBlocker(int x, int y, vec2 Pos0, vec2 Pos1) const
{
	const int Index = GetPureMapIndex(x, y);
	if(m_pTiles[Index].m_Index == TILE_THROUGH_ALL || (m_pFront && m_pFront[Index].m_Index == TILE_THROUGH_ALL))
		return true;
	if(m_pTiles[Index].m_Index == TILE_THROUGH_DIR && ((m_pTiles[Index].m_Flags == ROTATION_0 && Pos0.y < Pos1.y) ||
								  (m_pTiles[Index].m_Flags == ROTATION_90 && Pos0.x > Pos1.x) ||
								  (m_pTiles[Index].m_Flags == ROTATION_180 && Pos0.y > Pos1.y) ||
								  (m_pTiles[Index].m_Flags == ROTATION_270 && Pos0.x < Pos1.x)))
		return true;
	if(m_pFront && m_pFront[Index].m_Index == TILE_THROUGH_DIR && ((m_pFront[Index].m_Flags == ROTATION_0 && Pos0.y < Pos1.y) || (m_pFront[Index].m_Flags == ROTATION_90 && Pos0.x > Pos1.x) || (m_pFront[Index].m_Flags == ROTATION_180 && Pos0.y > Pos1.y) || (m_pFront[Index].m_Flags == ROTATION_270 && Pos0.x < Pos1.x)))
		return true;
	return false;
}

int CCollision::IsWallJump(int Index) const
{
	if(Index < 0)
		return 0;

	return m_pTiles[Index].m_Index == TILE_WALLJUMP;
}

int CCollision::IsNoLaser(int x, int y) const
{
	return (CCollision::GetTile(x, y) == TILE_NOLASER);
}

int CCollision::IsFrontNoLaser(int x, int y) const
{
	return (CCollision::GetFrontTile(x, y) == TILE_NOLASER);
}

int CCollision::IsTeleport(int Index) const
{
	if(Index < 0 || !m_pTele)
		return 0;

	if(m_pTele[Index].m_Type == TILE_TELEIN)
		return m_pTele[Index].m_Number;

	return 0;
}

int CCollision::IsEvilTeleport(int Index) const
{
	if(Index < 0 || !m_pTele)
		return 0;

	if(m_pTele[Index].m_Type == TILE_TELEINEVIL)
		return m_pTele[Index].m_Number;

	return 0;
}

bool CCollision::IsCheckTeleport(int Index) const
{
	if(Index < 0 || !m_pTele)
		return false;
	return m_pTele[Index].m_Type == TILE_TELECHECKIN;
}

bool CCollision::IsCheckEvilTeleport(int Index) const
{
	if(Index < 0 || !m_pTele)
		return false;
	return m_pTele[Index].m_Type == TILE_TELECHECKINEVIL;
}

int CCollision::IsTeleCheckpoint(int Index) const
{
	if(Index < 0 || !m_pTele)
		return 0;

	if(m_pTele[Index].m_Type == TILE_TELECHECK)
		return m_pTele[Index].m_Number;

	return 0;
}

int CCollision::IsTeleportWeapon(int Index) const
{
	if(Index < 0 || !m_pTele)
		return 0;

	if(m_pTele[Index].m_Type == TILE_TELEINWEAPON)
		return m_pTele[Index].m_Number;

	return 0;
}

int CCollision::IsTeleportHook(int Index) const
{
	if(Index < 0 || !m_pTele)
		return 0;

	if(m_pTele[Index].m_Type == TILE_TELEINHOOK)
		return m_pTele[Index].m_Number;

	return 0;
}

bool CCollision::IsSpeedup(int Index) const
{
	dbg_assert(Index >= 0, "Invalid speedup index %d", Index);
	return m_pSpeedup && m_pSpeedup[Index].m_Force > 0;
}

int CCollision::IsTune(int Index) const
{
	if(Index < 0 || !m_pTune)
		return 0;

	if(m_pTune[Index].m_Type)
		return m_pTune[Index].m_Number;

	return 0;
}

void CCollision::GetSpeedup(int Index, vec2 *pDir, int *pForce, int *pMaxSpeed, int *pType) const
{
	if(Index < 0 || !m_pSpeedup)
		return;
	float Angle = m_pSpeedup[Index].m_Angle * (pi / 180.0f);
	*pForce = m_pSpeedup[Index].m_Force;
	*pType = m_pSpeedup[Index].m_Type;
	*pDir = direction(Angle);
	if(pMaxSpeed)
		*pMaxSpeed = m_pSpeedup[Index].m_MaxSpeed;
}

int CCollision::GetSwitchType(int Index) const
{
	if(Index < 0 || !m_pSwitch)
		return 0;

	if(m_pSwitch[Index].m_Type > 0)
		return m_pSwitch[Index].m_Type;

	return 0;
}

int CCollision::GetSwitchNumber(int Index) const
{
	if(Index < 0 || !m_pSwitch)
		return 0;

	if(m_pSwitch[Index].m_Type > 0 && m_pSwitch[Index].m_Number > 0 && m_pSwitch[Index].m_Number <= m_HighestSwitchNumber)
		return m_pSwitch[Index].m_Number;

	return 0;
}

int CCollision::GetSwitchDelay(int Index) const
{
	if(Index < 0 || !m_pSwitch)
		return 0;

	if(m_pSwitch[Index].m_Type > 0)
		return m_pSwitch[Index].m_Delay;

	return 0;
}

int CCollision::MoverSpeed(int x, int y, vec2 *pSpeed) const
{
	const int Cell = MapIndexAt(x, y);
	int Index = m_pTiles[Cell].m_Index;

	if(Index != TILE_CP && Index != TILE_CP_F)
	{
		return 0;
	}

	vec2 Target;
	switch(m_pTiles[Cell].m_Flags)
	{
	case ROTATION_0:
		Target.x = 0.0f;
		Target.y = -4.0f;
		break;
	case ROTATION_90:
		Target.x = 4.0f;
		Target.y = 0.0f;
		break;
	case ROTATION_180:
		Target.x = 0.0f;
		Target.y = 4.0f;
		break;
	case ROTATION_270:
		Target.x = -4.0f;
		Target.y = 0.0f;
		break;
	default:
		Target = vec2(0.0f, 0.0f);
		break;
	}
	if(Index == TILE_CP_F)
	{
		Target *= 4.0f;
	}
	*pSpeed = Target;
	return Index;
}

bool CCollision::HasHookTeleIns() const
{
	return m_HasHookTeleIns || (OldTeleportHook() && !TeleData(0).empty());
}

int CCollision::GetPureMapIndex(float x, float y) const
{
	return MapIndexAt(round_to_int(x), round_to_int(y));
}

bool CCollision::TileExists(int Index) const
{
	if(Index < 0)
		return false;

	if((m_pTiles[Index].m_Index >= TILE_FREEZE && m_pTiles[Index].m_Index <= TILE_TELE_LASER_DISABLE) || (m_pTiles[Index].m_Index >= TILE_LFREEZE && m_pTiles[Index].m_Index <= TILE_LUNFREEZE))
		return true;
	if(m_pFront && ((m_pFront[Index].m_Index >= TILE_FREEZE && m_pFront[Index].m_Index <= TILE_TELE_LASER_DISABLE) || (m_pFront[Index].m_Index >= TILE_LFREEZE && m_pFront[Index].m_Index <= TILE_LUNFREEZE)))
		return true;
	if(m_pTele && (m_pTele[Index].m_Type == TILE_TELEIN || m_pTele[Index].m_Type == TILE_TELEINEVIL || m_pTele[Index].m_Type == TILE_TELECHECKINEVIL || m_pTele[Index].m_Type == TILE_TELECHECK || m_pTele[Index].m_Type == TILE_TELECHECKIN))
		return true;
	if(m_pSpeedup && m_pSpeedup[Index].m_Force > 0)
		return true;
	if(m_pDoor && m_pDoor[Index].m_Index)
		return true;
	if(m_pSwitch && m_pSwitch[Index].m_Type)
		return true;
	if(m_pTune && m_pTune[Index].m_Type)
		return true;
	return TileExistsNext(Index);
}

bool CCollision::TileExistsNext(int Index) const
{
	if(Index < 0)
		return false;
	int TileOnTheLeft = (Index - 1 > 0) ? Index - 1 : Index;
	int TileOnTheRight = (Index + 1 < m_Width * m_Height) ? Index + 1 : Index;
	int TileBelow = (Index + m_Width < m_Width * m_Height) ? Index + m_Width : Index;
	int TileAbove = (Index - m_Width > 0) ? Index - m_Width : Index;
	if(HasOutsideTiles() && (Index >= m_Width * m_Height || Index < m_Width || Index >= m_Width * (m_Height - 1) || Index % m_Width == 0 || Index % m_Width == m_Width - 1))
	{
		const vec2 Center = GetPos(Index);
		TileOnTheLeft = GetPureMapIndex(Center.x - 32, Center.y);
		TileOnTheRight = GetPureMapIndex(Center.x + 32, Center.y);
		TileBelow = GetPureMapIndex(Center.x, Center.y + 32);
		TileAbove = GetPureMapIndex(Center.x, Center.y - 32);
	}

	if((m_pTiles[TileOnTheRight].m_Index == TILE_STOP && m_pTiles[TileOnTheRight].m_Flags == ROTATION_270) || (m_pTiles[TileOnTheLeft].m_Index == TILE_STOP && m_pTiles[TileOnTheLeft].m_Flags == ROTATION_90))
		return true;
	if((m_pTiles[TileBelow].m_Index == TILE_STOP && m_pTiles[TileBelow].m_Flags == ROTATION_0) || (m_pTiles[TileAbove].m_Index == TILE_STOP && m_pTiles[TileAbove].m_Flags == ROTATION_180))
		return true;
	if(m_pTiles[TileOnTheRight].m_Index == TILE_STOPA || m_pTiles[TileOnTheLeft].m_Index == TILE_STOPA || ((m_pTiles[TileOnTheRight].m_Index == TILE_STOPS || m_pTiles[TileOnTheLeft].m_Index == TILE_STOPS)))
		return true;
	if(m_pTiles[TileBelow].m_Index == TILE_STOPA || m_pTiles[TileAbove].m_Index == TILE_STOPA || ((m_pTiles[TileBelow].m_Index == TILE_STOPS || m_pTiles[TileAbove].m_Index == TILE_STOPS) && m_pTiles[TileBelow].m_Flags | ROTATION_180 | ROTATION_0))
		return true;
	if(m_pFront)
	{
		if(m_pFront[TileOnTheRight].m_Index == TILE_STOPA || m_pFront[TileOnTheLeft].m_Index == TILE_STOPA || ((m_pFront[TileOnTheRight].m_Index == TILE_STOPS || m_pFront[TileOnTheLeft].m_Index == TILE_STOPS)))
			return true;
		if(m_pFront[TileBelow].m_Index == TILE_STOPA || m_pFront[TileAbove].m_Index == TILE_STOPA || ((m_pFront[TileBelow].m_Index == TILE_STOPS || m_pFront[TileAbove].m_Index == TILE_STOPS) && m_pFront[TileBelow].m_Flags | ROTATION_180 | ROTATION_0))
			return true;
		if((m_pFront[TileOnTheRight].m_Index == TILE_STOP && m_pFront[TileOnTheRight].m_Flags == ROTATION_270) || (m_pFront[TileOnTheLeft].m_Index == TILE_STOP && m_pFront[TileOnTheLeft].m_Flags == ROTATION_90))
			return true;
		if((m_pFront[TileBelow].m_Index == TILE_STOP && m_pFront[TileBelow].m_Flags == ROTATION_0) || (m_pFront[TileAbove].m_Index == TILE_STOP && m_pFront[TileAbove].m_Flags == ROTATION_180))
			return true;
	}
	if(m_pDoor)
	{
		if(m_pDoor[TileOnTheRight].m_Index == TILE_STOPA || m_pDoor[TileOnTheLeft].m_Index == TILE_STOPA || ((m_pDoor[TileOnTheRight].m_Index == TILE_STOPS || m_pDoor[TileOnTheLeft].m_Index == TILE_STOPS)))
			return true;
		if(m_pDoor[TileBelow].m_Index == TILE_STOPA || m_pDoor[TileAbove].m_Index == TILE_STOPA || ((m_pDoor[TileBelow].m_Index == TILE_STOPS || m_pDoor[TileAbove].m_Index == TILE_STOPS) && m_pDoor[TileBelow].m_Flags | ROTATION_180 | ROTATION_0))
			return true;
		if((m_pDoor[TileOnTheRight].m_Index == TILE_STOP && m_pDoor[TileOnTheRight].m_Flags == ROTATION_270) || (m_pDoor[TileOnTheLeft].m_Index == TILE_STOP && m_pDoor[TileOnTheLeft].m_Flags == ROTATION_90))
			return true;
		if((m_pDoor[TileBelow].m_Index == TILE_STOP && m_pDoor[TileBelow].m_Flags == ROTATION_0) || (m_pDoor[TileAbove].m_Index == TILE_STOP && m_pDoor[TileAbove].m_Flags == ROTATION_180))
			return true;
	}
	return false;
}

int CCollision::GetMapIndex(vec2 Pos) const
{
	const int Index = MapIndexAt(Pos);

	if(TileExists(Index))
		return Index;
	else
		return -1;
}

std::vector<int> CCollision::GetMapIndices(vec2 PrevPos, vec2 Pos, unsigned MaxIndices) const
{
	std::vector<int> vIndices;
	float d = distance(PrevPos, Pos);
	int End(d + 1);
	if(!d)
	{
		const int Index = MapIndexAt(Pos);

		if(TileExists(Index))
		{
			vIndices.push_back(Index);
			return vIndices;
		}
		else
			return vIndices;
	}
	else
	{
		int LastIndex = 0;
		for(int i = 0; i < End; i++)
		{
			float a = i / d;
			vec2 Tmp = mix(PrevPos, Pos, a);
			const int Index = MapIndexAt(Tmp);
			if(TileExists(Index) && LastIndex != Index)
			{
				if(MaxIndices && vIndices.size() > MaxIndices)
					return vIndices;
				vIndices.push_back(Index);
				LastIndex = Index;
			}
		}

		return vIndices;
	}
}

// Buffer variant of GetMapIndices — identical traversal and order, no heap
// allocation. Returns the count, or -1 when the result does not fit (the
// caller falls back to GetMapIndices to stay exact).
int CCollision::GetMapIndicesBuf(vec2 PrevPos, vec2 Pos, int *pInds, int MaxInds) const
{
	if(!pInds || MaxInds <= 0)
		return -1;
	int Count = 0;
	float d = distance(PrevPos, Pos);
	int End(d + 1);
	if(!d)
	{
		const int Index = MapIndexAt(Pos);
		if(TileExists(Index))
			pInds[Count++] = Index;
		return Count;
	}
	int LastIndex = 0;
	for(int i = 0; i < End; i++)
	{
		float a = i / d;
		vec2 Tmp = mix(PrevPos, Pos, a);
		const int Index = MapIndexAt(Tmp);
		if(TileExists(Index) && LastIndex != Index)
		{
			if(Count >= MaxInds)
				return -1;
			pInds[Count++] = Index;
			LastIndex = Index;
		}
	}
	return Count;
}

vec2 CCollision::GetPos(int Index) const
{
	if(Index < 0)
		return vec2(0, 0);
	if(HasOutsideTiles() && Index >= m_Width * m_Height)
		return m_pSimulationData->m_pOutside->m_vCenters[Index - m_Width * m_Height];

	int x = Index % m_Width;
	int y = Index / m_Width;
	return vec2(x * 32 + 16, y * 32 + 16);
}

int CCollision::GetTileIndex(int Index) const
{
	if(Index < 0)
		return 0;
	return m_pTiles[Index].m_Index;
}

int CCollision::GetFrontTileIndex(int Index) const
{
	if(Index < 0 || !m_pFront)
		return 0;
	return m_pFront[Index].m_Index;
}

int CCollision::GetTileFlags(int Index) const
{
	if(Index < 0)
		return 0;
	return m_pTiles[Index].m_Flags;
}

int CCollision::GetFrontTileFlags(int Index) const
{
	if(Index < 0 || !m_pFront)
		return 0;
	return m_pFront[Index].m_Flags;
}

int CCollision::GetIndex(int Nx, int Ny) const
{
	if(Nx < 0 || Nx >= m_Width || Ny < 0 || Ny >= m_Height)
		return m_pTiles ? GetTileIndex(OutsideIndex(Nx, Ny)) : 0;
	return m_pTiles[Ny * m_Width + Nx].m_Index;
}

int CCollision::GetIndex(vec2 PrevPos, vec2 Pos) const
{
	float Distance = distance(PrevPos, Pos);

	if(!Distance)
	{
		const int Index = MapIndexAt(Pos);
		if(m_pTele || IsSpeedup(Index))
			return Index;
	}

	const int DistanceRounded = std::ceil(Distance);
	for(int i = 0; i < DistanceRounded; i++)
	{
		float a = (float)i / Distance;
		vec2 Tmp = mix(PrevPos, Pos, a);
		const int Index = MapIndexAt(Tmp);
		if(m_pTele || IsSpeedup(Index))
			return Index;
	}

	return -1;
}

int CCollision::GetFrontIndex(int Nx, int Ny) const
{
	if(!m_pFront)
		return 0;
	if(Nx < 0 || Nx >= m_Width || Ny < 0 || Ny >= m_Height)
		return GetFrontTileIndex(OutsideIndex(Nx, Ny));
	return m_pFront[Ny * m_Width + Nx].m_Index;
}

int CCollision::GetFrontTile(int x, int y) const
{
	if(!m_pFront)
		return 0;
	const int Index = MapIndexAt(x, y);
	if(m_pFront[Index].m_Index == TILE_DEATH || m_pFront[Index].m_Index == TILE_NOLASER)
		return m_pFront[Index].m_Index;
	else
		return 0;
}

int CCollision::Entity(int x, int y, int Layer) const
{
	if(x < 0 || x >= m_Width || y < 0 || y >= m_Height)
		return 0;

	const int Index = y * m_Width + x;
	switch(Layer)
	{
	case LAYER_GAME:
		return m_pTiles[Index].m_Index - ENTITY_OFFSET;
	case LAYER_FRONT:
		return m_pFront[Index].m_Index - ENTITY_OFFSET;
	case LAYER_SWITCH:
		return m_pSwitch[Index].m_Type - ENTITY_OFFSET;
	case LAYER_TELE:
		return m_pTele[Index].m_Type - ENTITY_OFFSET;
	case LAYER_SPEEDUP:
		return m_pSpeedup[Index].m_Type - ENTITY_OFFSET;
	case LAYER_TUNE:
		return m_pTune[Index].m_Type - ENTITY_OFFSET;
	default:
		dbg_assert_failed("Invalid Layer: %d", Layer);
	}
}

void CCollision::SetCollisionAt(float x, float y, int Index)
{
	if(m_pSimulationData)
		WriteSimulationLayer(m_pSimulationData->m_pTiles, m_pTiles, LayerSize());
	m_pTiles[GetPureMapIndex(x, y)].m_Index = Index;
}

void CCollision::SetTuneZoneAt(float x, float y, int Zone)
{
	if(m_pSimulationData)
		WriteSimulationLayer(m_pSimulationData->m_pTune, m_pTune, LayerSize());
	if(!m_pTune)
		return;
	CTuneTile &Tile = m_pTune[GetPureMapIndex(x, y)];
	Tile.m_Type = TILE_TUNE;
	Tile.m_Number = std::clamp(Zone, 0, 255);
}

int CCollision::GetTuneZoneAt(float x, float y) const
{
	if(!m_pTune)
		return 0;
	return IsTune(GetPureMapIndex(x, y));
}

void CCollision::RestoreTuneTileAt(float x, float y, int Type, int Number)
{
	if(!m_pTune)
		return;
	if(m_pSimulationData)
		WriteSimulationLayer(m_pSimulationData->m_pTune, m_pTune, LayerSize());
	CTuneTile &Tile = m_pTune[GetPureMapIndex(x, y)];
	Tile.m_Type = Type;
	Tile.m_Number = Number;
}

void CCollision::SetTeleTileAt(float x, float y, int Type, int Number)
{
	if(m_pSimulationData)
		WriteSimulationLayer(m_pSimulationData->m_pTele, m_pTele, LayerSize());
	// Maps without a tele layer have no m_pTele at all — allocate a zeroed
	// fallback buffer so spawned teleports work on any map.
	if(!m_pTele)
	{
		if(m_Width <= 0 || m_Height <= 0)
			return;
		m_pTeleFallback = new CTeleTile[m_Width * m_Height];
		mem_zero(m_pTeleFallback, (size_t)m_Width * m_Height * sizeof(CTeleTile));
		m_pTele = m_pTeleFallback;
	}
	CTeleTile &Tile = m_pTele[GetPureMapIndex(x, y)];
	Tile.m_Type = (unsigned char)std::clamp(Type, 0, 255);
	Tile.m_Number = (unsigned char)std::clamp(Number, 0, 255);
	// The prediction resolves teleports through the load-time tables, not the
	// layer — refresh them so the spawned tile is actually used.
	RebuildTeleData();
}

int CCollision::GetTeleTileTypeAt(float x, float y) const
{
	if(!m_pTele)
		return 0;
	return m_pTele[GetPureMapIndex(x, y)].m_Type;
}

void CCollision::RestoreTeleTileAt(float x, float y, int Type, int Number)
{
	if(!m_pTele)
		return;
	if(m_pSimulationData)
		WriteSimulationLayer(m_pSimulationData->m_pTele, m_pTele, LayerSize());
	CTeleTile &Tile = m_pTele[GetPureMapIndex(x, y)];
	Tile.m_Type = (unsigned char)std::clamp(Type, 0, 255);
	Tile.m_Number = (unsigned char)std::clamp(Number, 0, 255);
	RebuildTeleData();
}

void CCollision::SetSpeedupAt(float x, float y, int Force, int MaxSpeed, int Angle)
{
	if(m_pSimulationData)
		WriteSimulationLayer(m_pSimulationData->m_pSpeedup, m_pSpeedup, LayerSize());
	// Maps without a speedup layer have no m_pSpeedup at all — allocate a
	// zeroed fallback buffer so the physics (IsSpeedup/GetSpeedup) still sees
	// the spawned tile.
	if(!m_pSpeedup)
	{
		if(m_Width <= 0 || m_Height <= 0)
			return;
		m_pSpeedupFallback = new CSpeedupTile[m_Width * m_Height];
		mem_zero(m_pSpeedupFallback, (size_t)m_Width * m_Height * sizeof(CSpeedupTile));
		m_pSpeedup = m_pSpeedupFallback;
	}
	CSpeedupTile &Tile = m_pSpeedup[GetPureMapIndex(x, y)];
	// Plain tile id: the map format stores the speedup type WITHOUT the entity
	// offset and both the physics and the renderer compare it directly.
	Tile.m_Type = TILE_SPEED_BOOST;
	Tile.m_Force = (unsigned char)std::clamp(Force, 0, 255);
	Tile.m_MaxSpeed = (unsigned char)std::clamp(MaxSpeed, 0, 255);
	Tile.m_Angle = (short)std::clamp(Angle, 0, 359);
}

void CCollision::GetSpeedupTileAt(float x, float y, int *pType, int *pForce, int *pMaxSpeed, int *pAngle) const
{
	if(pType)
		*pType = 0;
	if(pForce)
		*pForce = 0;
	if(pMaxSpeed)
		*pMaxSpeed = 0;
	if(pAngle)
		*pAngle = 0;
	if(!m_pSpeedup)
		return;
	const CSpeedupTile &Tile = m_pSpeedup[GetPureMapIndex(x, y)];
	if(pType)
		*pType = Tile.m_Type; // raw layer value, restore writes it back as-is
	if(pForce)
		*pForce = Tile.m_Force;
	if(pMaxSpeed)
		*pMaxSpeed = Tile.m_MaxSpeed;
	if(pAngle)
		*pAngle = Tile.m_Angle;
}

void CCollision::RestoreSpeedupAt(float x, float y, int Type, int Force, int MaxSpeed, int Angle)
{
	if(!m_pSpeedup)
		return;
	if(m_pSimulationData)
		WriteSimulationLayer(m_pSimulationData->m_pSpeedup, m_pSpeedup, LayerSize());
	CSpeedupTile &Tile = m_pSpeedup[GetPureMapIndex(x, y)];
	Tile.m_Type = (unsigned char)std::clamp(Type, 0, 255);
	Tile.m_Force = (unsigned char)std::clamp(Force, 0, 255);
	Tile.m_MaxSpeed = (unsigned char)std::clamp(MaxSpeed, 0, 255);
	Tile.m_Angle = (short)std::clamp(Angle, 0, 359);
}

void CCollision::SetDoorCollisionAt(float x, float y, unsigned char Type, unsigned char Flags, unsigned char Number)
{
	if(!m_pDoor)
		return;
	if(m_pSimulationData)
		WriteSimulationLayer(m_pSimulationData->m_pDoor, m_pDoor, LayerSize());
	const int Index = GetPureMapIndex(x, y);
	m_pDoor[Index].m_Index = Type;
	m_pDoor[Index].m_Flags = Flags;
	m_pDoor[Index].m_Number = Number;
}

void CCollision::GetDoorTile(int Index, CDoorTile *pDoorTile) const
{
	if(!m_pDoor || Index < 0 || !m_pDoor[Index].m_Index)
	{
		pDoorTile->m_Index = 0;
		pDoorTile->m_Flags = 0;
		pDoorTile->m_Number = 0;
		return;
	}
	*pDoorTile = m_pDoor[Index];
}

void ThroughOffset(vec2 Pos0, vec2 Pos1, int *pOffsetX, int *pOffsetY)
{
	float x = Pos0.x - Pos1.x;
	float y = Pos0.y - Pos1.y;
	if(absolute(x) > absolute(y))
	{
		if(x < 0)
		{
			*pOffsetX = -32;
			*pOffsetY = 0;
		}
		else
		{
			*pOffsetX = 32;
			*pOffsetY = 0;
		}
	}
	else
	{
		if(y < 0)
		{
			*pOffsetX = 0;
			*pOffsetY = -32;
		}
		else
		{
			*pOffsetX = 0;
			*pOffsetY = 32;
		}
	}
}

int CCollision::IntersectNoLaser(vec2 Pos0, vec2 Pos1, vec2 *pOutCollision, vec2 *pOutBeforeCollision) const
{
	float Distance = distance(Pos0, Pos1);
	vec2 Last = Pos0;

	const int DistanceRounded = std::ceil(Distance);
	for(int i = 0; i < DistanceRounded; i++)
	{
		float a = i / Distance;
		vec2 Pos = mix(Pos0, Pos1, a);
		const int Index = GetPureMapIndex(Pos);
		const int Tile = GetTileIndex(Index);
		if(Tile == TILE_SOLID || Tile == TILE_NOHOOK || Tile == TILE_NOLASER || GetFrontTileIndex(Index) == TILE_NOLASER)
		{
			if(pOutCollision)
				*pOutCollision = Pos;
			if(pOutBeforeCollision)
				*pOutBeforeCollision = Last;
			if(GetFrontTileIndex(Index) == TILE_NOLASER)
				return GetFrontCollisionAt(Pos.x, Pos.y);
			else
				return GetCollisionAt(Pos.x, Pos.y);
		}
		Last = Pos;
	}
	if(pOutCollision)
		*pOutCollision = Pos1;
	if(pOutBeforeCollision)
		*pOutBeforeCollision = Pos1;
	return 0;
}

int CCollision::IntersectNoLaserNoWalls(vec2 Pos0, vec2 Pos1, vec2 *pOutCollision, vec2 *pOutBeforeCollision) const
{
	float Distance = distance(Pos0, Pos1);
	vec2 Last = Pos0;

	const int DistanceRounded = std::ceil(Distance);
	for(int i = 0; i < DistanceRounded; i++)
	{
		float a = (float)i / Distance;
		vec2 Pos = mix(Pos0, Pos1, a);
		if(IsNoLaser(round_to_int(Pos.x), round_to_int(Pos.y)) || IsFrontNoLaser(round_to_int(Pos.x), round_to_int(Pos.y)))
		{
			if(pOutCollision)
				*pOutCollision = Pos;
			if(pOutBeforeCollision)
				*pOutBeforeCollision = Last;
			if(IsNoLaser(round_to_int(Pos.x), round_to_int(Pos.y)))
				return GetCollisionAt(Pos.x, Pos.y);
			else
				return GetFrontCollisionAt(Pos.x, Pos.y);
		}
		Last = Pos;
	}
	if(pOutCollision)
		*pOutCollision = Pos1;
	if(pOutBeforeCollision)
		*pOutBeforeCollision = Pos1;
	return 0;
}

int CCollision::IntersectAir(vec2 Pos0, vec2 Pos1, vec2 *pOutCollision, vec2 *pOutBeforeCollision) const
{
	float Distance = distance(Pos0, Pos1);
	vec2 Last = Pos0;

	const int DistanceRounded = std::ceil(Distance);
	for(int i = 0; i < DistanceRounded; i++)
	{
		float a = (float)i / Distance;
		vec2 Pos = mix(Pos0, Pos1, a);
		if(IsSolid(round_to_int(Pos.x), round_to_int(Pos.y)) || (!GetTile(round_to_int(Pos.x), round_to_int(Pos.y)) && !GetFrontTile(round_to_int(Pos.x), round_to_int(Pos.y))))
		{
			if(pOutCollision)
				*pOutCollision = Pos;
			if(pOutBeforeCollision)
				*pOutBeforeCollision = Last;
			if(!GetTile(round_to_int(Pos.x), round_to_int(Pos.y)) && !GetFrontTile(round_to_int(Pos.x), round_to_int(Pos.y)))
				return -1;
			else if(!GetTile(round_to_int(Pos.x), round_to_int(Pos.y)))
				return GetTile(round_to_int(Pos.x), round_to_int(Pos.y));
			else
				return GetFrontTile(round_to_int(Pos.x), round_to_int(Pos.y));
		}
		Last = Pos;
	}
	if(pOutCollision)
		*pOutCollision = Pos1;
	if(pOutBeforeCollision)
		*pOutBeforeCollision = Pos1;
	return 0;
}

int CCollision::IsTimeCheckpoint(int Index) const
{
	if(Index < 0)
		return -1;

	int z = m_pTiles[Index].m_Index;
	if(z >= TILE_TIME_CHECKPOINT_FIRST && z <= TILE_TIME_CHECKPOINT_LAST)
		return z - TILE_TIME_CHECKPOINT_FIRST;
	return -1;
}

int CCollision::IsFrontTimeCheckpoint(int Index) const
{
	if(Index < 0 || !m_pFront)
		return -1;

	int z = m_pFront[Index].m_Index;
	if(z >= TILE_TIME_CHECKPOINT_FIRST && z <= TILE_TIME_CHECKPOINT_LAST)
		return z - TILE_TIME_CHECKPOINT_FIRST;
	return -1;
}

vec2 CCollision::TeleAllGet(int Number, size_t Offset)
{
	for(int Type = 0; Type < 4; ++Type)
	{
		const auto &vPositions = ReadTeleData(TeleData(Type), Number);
		if(Offset < vPositions.size())
			return vPositions[Offset];
		Offset -= vPositions.size();
	}
	return vec2(-1, -1);
}

size_t CCollision::TeleAllSize(int Number)
{
	size_t Total = 0;
	for(int Type = 0; Type < 4; ++Type)
		Total += ReadTeleData(TeleData(Type), Number).size();
	return Total;
}
