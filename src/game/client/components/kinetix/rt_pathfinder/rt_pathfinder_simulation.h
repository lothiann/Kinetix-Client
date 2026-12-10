#ifndef GAME_CLIENT_COMPONENTS_KINETIX_RT_PATHFINDER_RT_PATHFINDER_SIMULATION_H
#define GAME_CLIENT_COMPONENTS_KINETIX_RT_PATHFINDER_RT_PATHFINDER_SIMULATION_H

#include <cstddef>
#include <memory>

class CGameWorld;

// Capture a live root on the main thread, then transfer this object to the
// worker. Checkpoints captured from a restored worker world share owned map
// layers, teleporter tables and identical immutable tuning. Every restored
// world owns its writable resources and can outlive all of its snapshots.
class CRtPfSimulationSnapshot
{
public:
	CRtPfSimulationSnapshot();
	~CRtPfSimulationSnapshot();
	CRtPfSimulationSnapshot(CRtPfSimulationSnapshot &&) noexcept;
	CRtPfSimulationSnapshot &operator=(CRtPfSimulationSnapshot &&) noexcept;
	CRtPfSimulationSnapshot(const CRtPfSimulationSnapshot &) = delete;
	CRtPfSimulationSnapshot &operator=(const CRtPfSimulationSnapshot &) = delete;

	// Source must remain quiescent during capture (call between world ticks).
	// On failure an existing snapshot remains intact. Unsupported populated
	// entity types fail capture instead of silently dropping simulation state.
	bool Capture(const CGameWorld &World);
	bool Restore(CGameWorld &World) const;

	// Retained object/buffer bytes, including shared storage once per snapshot.
	// Allocator/control-block overhead is excluded; tree nodes are estimated.
	size_t MemoryUsage() const;
	// Charge Model.MemoryUsage() once per epoch, then this method for each
	// checkpoint. Private allocations always count; shared buffers count only
	// when their allocation differs from Model, including detached map layers.
	// An empty Model gives the same result as MemoryUsage().
	size_t MemoryUsageComparedTo(const CRtPfSimulationSnapshot &Model) const;
	// The shared part of MemoryUsage, useful for charging an unchanged epoch's
	// model once and MemoryUsage() - SharedMemoryUsage() per checkpoint. If a
	// branch changes map layers, charge its distinct shared buffers separately
	// or use the conservative full MemoryUsage() for that branch's checkpoints.
	size_t SharedMemoryUsage() const;

private:
	std::unique_ptr<CGameWorld> m_pWorld;
};

#endif // GAME_CLIENT_COMPONENTS_KINETIX_RT_PATHFINDER_RT_PATHFINDER_SIMULATION_H
