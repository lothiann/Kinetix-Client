#include "rt_pathfinder_simulation.h"

#include <game/client/prediction/gameworld.h>

#include <utility>

CRtPfSimulationSnapshot::CRtPfSimulationSnapshot() = default;
CRtPfSimulationSnapshot::~CRtPfSimulationSnapshot() = default;
CRtPfSimulationSnapshot::CRtPfSimulationSnapshot(CRtPfSimulationSnapshot &&) noexcept = default;
CRtPfSimulationSnapshot &CRtPfSimulationSnapshot::operator=(CRtPfSimulationSnapshot &&) noexcept = default;

bool CRtPfSimulationSnapshot::Capture(const CGameWorld &World)
{
	auto pWorld = std::make_unique<CGameWorld>();
	if(!pWorld->CopyWorldForSimulation(World, true))
		return false;
	m_pWorld = std::move(pWorld);
	return true;
}

bool CRtPfSimulationSnapshot::Restore(CGameWorld &World) const
{
	return m_pWorld && World.CopyWorldForSimulation(*m_pWorld);
}

size_t CRtPfSimulationSnapshot::MemoryUsage() const
{
	return sizeof(*this) + (m_pWorld ? m_pWorld->SimulationMemoryUsage() : 0);
}

size_t CRtPfSimulationSnapshot::MemoryUsageComparedTo(const CRtPfSimulationSnapshot &Model) const
{
	if(!m_pWorld)
		return sizeof(*this);
	return sizeof(*this) + (Model.m_pWorld ? m_pWorld->SimulationMemoryUsageComparedTo(*Model.m_pWorld) : m_pWorld->SimulationMemoryUsage());
}

size_t CRtPfSimulationSnapshot::SharedMemoryUsage() const
{
	return m_pWorld ? m_pWorld->SimulationMemoryUsage() - m_pWorld->SimulationMemoryUsage(false) : 0;
}
