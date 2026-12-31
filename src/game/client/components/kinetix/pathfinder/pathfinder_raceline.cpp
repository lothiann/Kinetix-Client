// Raceline: Retake from the captured world. The first beam uses only map
// geometry; subsequent beams can also defend a verified run of their own.
#include <game/client/components/kinetix/kinetix.h>
#include <game/client/components/kinetix/kinetix_internal.h>
#include <game/client/prediction/entities/laser.h>
#include <game/client/prediction/entities/pickup.h>
#include <game/client/prediction/entities/projectile.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <queue>
#include <semaphore>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
	namespace Raceline
	{
		using Time = std::chrono::steady_clock;
		using Input = CNetObj_PlayerInput;
		using World = CGameWorld;
		using Net = CNetObj_CharacterCore;
		using Preview = CBotNet::SPfSearchPreview;
		constexpr float INF = 1.e20f;
		struct Trace
		{
			Net core{};
			int jumps = 0;
			vec2 prev{};
			vec2 exactVel{}, exactHookPos{}, exactHookDir{}, hookBase{};
			int start = -1, finish = -1, pending = 0, raceFinish = -1;
			int freeze = 0, freezeStart = 0, jumpLimit = 2, checkpoint = 0, shots = 0;
			int airAge = -1;
			bool rifle = false;
			bool onIce = false, jetpack = false, endless = false, live = false, deep = false, teleHook = false;
			bool immobilized() const { return freeze || deep; }
			bool spareJump() const { return !endless && !immobilized() && !live && jumpLimit > 0 && !(core.m_Jumped & 2); }
			vec2 pos() const { return vec2(core.m_X, core.m_Y); }
			vec2 vel() const { return vec2(core.m_VelX / 256.f, core.m_VelY / 256.f); }
		};

		CCharacter *local(World &world)
		{
			return world.GetCharacterById(world.m_LocalClientId);
		}
		struct Plan;

		// All passes share one team. Workers only write to their own
		// worlds and indexed results. The coordinator reduces in proposal order.
		struct Run
		{
			CBotNet::PfAStarRunContext &context;
			const Time::time_point began = Time::now();
			Time::time_point lastWork = began, nextPreview = began, nextVisual = began;
			const int lanes;
			struct alignas(64) Worker
			{
				std::binary_semaphore ready{0};
				std::thread thread;
			};
			std::array<Worker, 32> workers;
			std::array<std::unique_ptr<World>, 32> scratch;
			std::binary_semaphore done{0};
			std::atomic<int> remaining{0};
			static constexpr int Block = 8;
			alignas(64) std::atomic<int> nextBlock{0};
			alignas(64) std::function<void(int, int)> evaluate;
			int count = 0;
			bool closing = false, failed = false;
			int expanded = 0, rootInputs = 0;
			uint64_t nodes = 0, storage = 0;
			float initial = INF;
			std::function<void(const Plan &, float)> preview;
			std::function<void(const PfChunkResult &, const Trace &, float)> visual;
			std::function<void()> service;
			bool restart = false;

			explicit Run(CBotNet::PfAStarRunContext &ctx) : context(ctx), lanes(std::clamp(ctx.Threads, 1, 32))
			{
				for(int i = 0; i < lanes; ++i)
					scratch[i] = std::make_unique<World>();
				for(int i = 1; i < lanes; ++i)
					workers[i].thread = std::thread([this, i]() {
						for(;;)
						{
							workers[i].ready.acquire();
							if(closing)
								return;
							process(i);
							if(remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
								done.release();
						}
					});
			}
			~Run()
			{
				closing = true;
				for(int i = 1; i < lanes; ++i)
					workers[i].ready.release();
				for(int i = 1; i < lanes; ++i)
					workers[i].thread.join();
			}
			void process(int lane)
			{
				// Sibling proposals share the same source world. Keep them together
				// when possible, without imposing a barrier per parent or changing
				// the order in which their results are reduced.
				if(count < lanes * Block * 2)
				{
					for(int i = lane; i < count; i += lanes)
						evaluate(i, lane);
					return;
				}
				for(int base = lane * Block; base < count; base = nextBlock.fetch_add(Block, std::memory_order_relaxed))
					for(int i = base; i < std::min(count, base + Block); ++i)
						evaluate(i, lane);
			}
			template<typename F>
			void parallel(int size, F &&fn)
			{
				const int activeLanes = std::min(size, lanes);
				if(activeLanes < 2)
				{
					for(int i = 0; i < size; ++i)
						fn(i, 0);
					return;
				}
				count = size;
				if(size >= lanes * Block * 2)
					nextBlock.store(lanes * Block, std::memory_order_relaxed);
				evaluate = std::ref(fn);
				remaining.store(activeLanes - 1, std::memory_order_relaxed);
				for(int i = 1; i < activeLanes; ++i)
					workers[i].ready.release();
				process(0);
				done.acquire();
				evaluate = nullptr;
			}
			bool cancelled() const
			{
				return obsolete() || (context.pCancel && context.pCancel->load(std::memory_order_relaxed));
			}
			bool obsolete() const
			{
				return (context.pRebuildPending && context.pRebuildPending->load(std::memory_order_relaxed)) ||
				       (context.LivePrefix && context.pOwner &&
					       (context.pOwner->m_RtPfThreadCancel.load(std::memory_order_relaxed) ||
						       context.pOwner->m_RtPfFreshRootRequested.load(std::memory_order_relaxed)));
			}
			bool active() const { return !failed && !restart && !cancelled(); }
			bool previewDue() const { return Time::now() >= nextPreview; }
			void account(int parents, int candidates)
			{
				// Statistics may saturate; they must never bound the search itself.
				expanded = int(std::min<int64_t>(INT_MAX, int64_t(expanded) + parents));
				nodes += candidates;
				if(service && previewDue())
					service();
				const int percent = std::clamp(context.Performance, 1, 100);
				if(percent == 100)
					return;
				const auto now = Time::now();
				if(now - lastWork < std::chrono::milliseconds(2))
					return;
				const auto resume = now + (now - lastWork) * (100 - percent) / percent;
				while(active() && Time::now() < resume)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				lastWork = Time::now();
			}
			bool restore(World &to, const World &from) const
			{
				return context.FastSim ? to.RestoreWorldForSimulation(from) : to.CopyWorldForSimulation(from);
			}

			// A negative fire value is internal only: move without pressing fire.
			// Materialize counters again during continuous replay before publishing.
			static Input command(const CCharacter &tee, Input in)
			{
				const auto &prev = tee.GetLatestInput();
				if(in.m_Fire < 0)
					in.m_Fire = ((prev.m_Fire & 63) + (prev.m_Fire & 1)) & 63;
				in.m_NextWeapon = prev.m_NextWeapon & 63;
				in.m_PrevWeapon = prev.m_PrevWeapon & 63;
				if(!in.m_TargetX && !in.m_TargetY)
					in.m_TargetY = -1;
				return in;
			}
			bool step(World &world, const Input &proposal) const
			{
				CCharacter *tee = local(world);
				const int64_t offset = (int64_t)world.GameTick() - context.SimStartTick;
				if(!tee || world.GameTick() >= INT_MAX - 1 || offset < 0 || offset >= INT_MAX - 2 || rootInputs + offset >= INT_MAX)
					return false;
				const auto &core = *tee->Core();
				if((proposal.m_Hook && core.m_HookTick == INT_MAX) || (proposal.m_Jump && core.m_JumpedTotal == INT_MAX))
					return false;
				const Input in = command(*tee, proposal);
				if(context.LivePrefix && context.pRtExternalInputs && !context.pRtExternalInputs->empty())
				{
					const auto &others = *context.pRtExternalInputs;
					const int tick = world.GameTick() + 1;
					auto earlier = [](const auto &item, int t) { return item.Tick < t; };
					const auto held = std::lower_bound(others.begin(), others.end(), 0, earlier);
					const auto remote = std::lower_bound(held, others.end(), tick, earlier);
					auto dispatch = [&](auto fn) {
						auto apply = [&](const auto &item) {
							if(CCharacter *other = world.GetCharacterById(item.ClientId))
								(other->*fn)(&item.Input);
						};
						auto it = others.begin();
						while(it != held && it->ClientId < context.LocalID)
							apply(*it++);
						(tee->*fn)(&in);
						while(it != held)
							apply(*it++);
						for(it = remote; it != others.end() && it->Tick == tick; ++it)
							apply(*it);
					};
					dispatch(&CCharacter::OnDirectInput);
					++world.m_GameTick;
					dispatch(&CCharacter::OnPredictedInput);
				}
				else
				{
					tee->OnDirectInput(&in);
					++world.m_GameTick;
					tee->OnPredictedInput(&in);
				}
				world.Tick();
				return local(world) != nullptr;
			}
		};

		// Static support geometry belongs to the captured map, not to a pass.
		// Build once on the coordinator; candidate workers only read this index.
		struct Surfaces
		{
			struct Pad
			{
				float x0, x1, y;
			};
			struct Floor
			{
				int row;
				float clearance;
			};
			std::vector<std::vector<Floor>> columns;
			std::vector<std::vector<Pad>> rows;

			explicit Surfaces(int w, int h) : columns(w), rows(h) {}
			bool build(const CCollision &map, const std::vector<uint8_t> &open, int w, int h, const Run &run, vec2 origin)
			{
				for(int y = 3; y < h; ++y)
				{
					if(!run.active())
						return false;
					int begin = -1;
					for(int x = 0; x <= w; ++x)
					{
						const int k = x + w * y;
						const bool solid = x < w && map.CheckPoint(origin + vec2(32 * x + 16, 32 * y + 16)) && open[k - w] && open[k - 2 * w];
						const bool usable = solid && open[k - 3 * w];
						if(solid)
							columns[x].push_back({y, usable ? 1.f : .55f});
						if(usable && begin < 0)
							begin = x;
						if(!usable && begin >= 0)
						{
							rows[y].push_back({origin.x + 32 * begin - 10, origin.x + 32 * x + 10, origin.y + y * 32 - 17});
							begin = -1;
						}
					}
				}
				return true;
			}
			size_t bytes() const
			{
				size_t size = sizeof(*this) + columns.capacity() * sizeof(columns[0]) + rows.capacity() * sizeof(rows[0]);
				for(const auto &column : columns)
					size += column.capacity() * sizeof(Floor);
				for(const auto &row : rows)
					size += row.capacity() * sizeof(Pad);
				return size;
			}
		};

		struct Field
		{
			Run &run;
			const CCollision &map;
			const SPfSearchGrid grid;
			const int w, h;
			std::vector<float> dist;
			std::vector<int> aim;
			std::vector<uint8_t> open, enter, frozen;
			// Dijkstra stops on the dry side of a bank. A shoreline is an
			// approach to try, never a promise of control on the other side.
			std::vector<int> depth, shore;
			mutable std::unique_ptr<Surfaces> surfaceIndex;
			const Surfaces *surfaces() const
			{
				if(!surfaceIndex)
				{
					auto index = std::make_unique<Surfaces>(w, h);
					if(!index->build(map, open, w, h, run, grid.m_Origin))
						return nullptr;
					surfaceIndex = std::move(index);
				}
				return surfaceIndex.get();
			}
			bool crossings = false, trialIce = false;
			const bool hookPortals = map.HasHookTeleIns();
			std::vector<uint8_t> blocked, paintedFinish;
			std::array<bool, 256> valid{};
			vec2 center(int i) const { return grid.Center(i); }
			int cell(vec2 p) const { return grid.Cell(p); }
			int physical(int i) const { return grid.Physical(map, i); }
			bool touches(const std::vector<uint8_t> &mask, vec2 a, vec2 b) const
			{
				return !mask.empty() && PfLineTouchesForbidden(mask.data(), w, h, a - grid.m_Origin, b - grid.m_Origin);
			}
			static bool wall(int t) { return t == TILE_SOLID || t == TILE_NOHOOK || t == TILE_DEATH; }
			static bool ice(int t) { return t == TILE_FREEZE || t == TILE_DFREEZE || t == TILE_LFREEZE; }
			bool unfreeze(int k) const { return map.GetTileIndex(physical(k)) == TILE_UNFREEZE || map.GetFrontTileIndex(physical(k)) == TILE_UNFREEZE; }

			// Static stoppers constrain directed movement, not tile occupancy.
			// Switch-dependent restrictions still belong to each native world.
			std::vector<uint8_t> stopperNear;
			void findStoppers()
			{
				for(int i = 0; i < w * h; ++i)
				{
					const auto stop = [](int t) { return t == TILE_STOP || t == TILE_STOPS || t == TILE_STOPA; };
					if(!stop(map.GetTileIndex(physical(i))) && !stop(map.GetFrontTileIndex(physical(i))))
						continue;
					if(stopperNear.empty())
						stopperNear.resize(w * h);
					for(int dy = -1; dy <= 1; ++dy)
						for(int dx = -1; dx <= 1; ++dx)
							if(i % w + dx >= 0 && i % w + dx < w && i / w + dy >= 0 && i / w + dy < h)
								stopperNear[i + dx + dy * w] = 1;
				}
			}
			bool moveClear(vec2 from, vec2 to) const
			{
				if(stopperNear.empty())
					return true;
				const vec2 delta = to - from;
				const float len = length(delta);
				const int steps = int(len) + 1;
				for(int i = 0; i <= steps; ++i)
				{
					const vec2 p = mix(from, to, len > 0 ? std::min(1.f, i / len) : 0.f);
					if(stopperNear[cell(p)] && ClampVel(map.GetMoveRestrictions(p), delta) != delta)
						return false;
				}
				return true;
			}
			bool movement(int from, int to) const
			{
				if(stopperNear.empty() || (!stopperNear[from] && !stopperNear[to]))
					return true;
				return moveClear(center(from), center(to));
			}

			int level(int i) const { return depth.empty() ? 0 : depth[i]; }
			bool connects(int from, int to) const { return open[to] && level(from) == level(to); }
			// Preserve a true point gap, but don't cut across a single frozen
			// corner when the free orthogonal step is available. A gap still
			// requires an actual freeze-free swept step in the game world.
			bool diagonal(int a, int b) const
			{
				return (open[a] && open[b]) || (frozen[a] && frozen[b]);
			}
			Field(Run &exec, World &root) : run(exec), map(*root.Collision()), grid(map, run.context), w(grid.m_Width), h(grid.m_Height), dist(w * h, INF), open(w * h), enter(w * h), frozen(w * h)
			{
				findStoppers();
				build(root);
			}
			void build(World &root)
			{
				const auto &ctx = run.context;
				if(!ctx.vOutsideForbidden.empty() || (ctx.pForbiddenGrid && std::any_of(ctx.pForbiddenGrid, ctx.pForbiddenGrid + map.GetWidth() * map.GetHeight(), [](unsigned char v) { return v != 0; })))
					blocked = grid.Mask(ctx.pForbiddenGrid, ctx.vOutsideForbidden);
				if(!ctx.TargetValid && ctx.pCustomFinishGrid)
					paintedFinish = grid.Mask(ctx.pCustomFinishGrid, ctx.vOutsideFinish);
				std::array<std::vector<int>, 256> arrivals;
				std::vector<uint8_t> leave(w * h);
				const bool hasRandom = root.m_Core.m_pPrng != nullptr;
				if(map.TeleLayer())
					for(int num = 1; num < 256; ++num)
					{
						const auto &exits = root.Collision()->TeleOuts(num - 1);
						for(auto out : exits)
						{
							leave[cell(out)] = num;
							if(!hasRandom)
								break;
						}
						valid[num] = !exits.empty();
					}
				using Entry = std::pair<float, int>;
				std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> q;
				int wave = 0;
				auto relax = [&](int i, float d, int approach = -1) {
					if(d < dist[i] && (!wave || depth[i] >= wave))
					{
						dist[i] = d;
						if(wave)
						{
							depth[i] = wave;
							shore[i] = approach;
						}
						q.emplace(d, i);
					}
				};
				std::vector<int> rim, releases, deepReleases;
				std::vector<uint8_t> seen(w * h);
				auto expose = [&](int i) {
					if(!seen[i])
					{
						seen[i] = 1;
						rim.push_back(i);
					}
				};
				for(int i = 0; i < w * h; i++)
				{
					if((i & 4095) == 0 && run.cancelled())
						return;
					const int tile = physical(i);
					int g = map.GetTileIndex(tile), f = map.GetFrontTileIndex(tile);
					if(wall(g) || wall(f) || (!blocked.empty() && blocked[i]) || map.IsCheckTeleport(tile) || map.IsCheckEvilTeleport(tile))
						continue;
					int num = map.IsTeleport(tile) + map.IsEvilTeleport(tile);
					if(num && !valid[num])
						continue;
					frozen[i] = ice(g) || ice(f);
					open[i] = !frozen[i];
					if(open[i] && (g == TILE_UNFREEZE || f == TILE_UNFREEZE))
						releases.push_back(i);
					if(open[i] && (g == TILE_DUNFREEZE || f == TILE_DUNFREEZE))
						deepReleases.push_back(i);
					if(num)
					{
						arrivals[num].push_back(i);
						enter[i] = num;
					}
					if(ctx.TargetValid            ? i == cell(ctx.TargetPoint) || distance(center(i), ctx.TargetPoint) <= ctx.GoalRadius :
						ctx.pCustomFinishGrid ? paintedFinish[i] != 0 :
									g == TILE_FINISH || f == TILE_FINISH)
					{
						if(frozen[i])
							expose(i);
						else
							relax(i, 0);
					}
				}
				// Complete each dry component before discovering approaches in the
				// next one. The boundary flood cannot relax a frozen vertex, add
				// a steering target inside ice, or replace an existing dry path.
				size_t cursor = 0;
				for(;;)
				{
					while(!q.empty())
					{
						if(!run.active())
							return;
						auto [d, i] = q.top();
						q.pop();
						if(dist[i] != d)
							continue;
						if(int n = leave[i])
						{
							for(int in : arrivals[n])
							{
								if(frozen[in])
									expose(in);
								else
									relax(in, d + 12.f);
							}
							arrivals[n].clear();
						}
						int x = i % w, y = i / w;
						for(int dy = -1; dy <= 1; dy++)
							for(int dx = -1; dx <= 1; dx++)
							{
								if((!dx && !dy) || x + dx < 0 || x + dx >= w || y + dy < 0 || y + dy >= h)
									continue;
								int j = i + dx + dy * w;
								if(enter[j] || !movement(j, i))
									continue;
								if(frozen[j] && (!dx || !dy))
									expose(j);
								if(open[j] && (!dx || !dy || diagonal(i + dx, i + dy * w)))
									relax(j, d + (dx && dy ? 45.254834f : 32.f));
							}
					}
					if(!wave)
					{
						const CCharacter *tee = local(root);
						crossings = dist[cell(tee->m_Pos)] >= INF / 2 || tee->m_FreezeTime || tee->Core()->m_IsInFreeze || tee->Core()->m_LiveFrozen || tee->Core()->m_DeepFrozen;
						if(!crossings)
							break;
						depth.resize(dist.size(), INT_MAX);
						shore.resize(dist.size(), -1);
						for(size_t i = 0; i < dist.size(); ++i)
							if(dist[i] < INF / 2)
								depth[i] = 0;
					}
					auto approach = [&](int from, int iceCell) {
						if(!open[from] || depth[from] != INT_MAX || enter[from] || !movement(from, iceCell))
							return;
						depth[from] = wave + 1;
						shore[from] = iceCell;
						dist[from] = 0;
						q.emplace(0, from);
					};
					// A shaft can be capped: look for side entrances above its throat.
					// Air between two frozen sections need not restore control. Only
					// cross() can confirm the flight from the actual approach world.
					auto shafts = [&](const std::vector<int> &exits, bool deep) {
						for(int exit : exits)
						{
							if(!run.active())
								return;
							if(depth[exit] != wave || enter[exit])
								continue;
							bool through = false;
							for(int j = exit - w; j >= 0 && (open[j] || frozen[j]) && !enter[j] && movement(j, j + w); j -= w)
							{
								if(!frozen[j])
								{
									if(!deep && depth[j] != wave && !(through && depth[j] < wave))
										break;
									continue;
								}
								const bool deepTile = map.GetTileIndex(physical(j)) == TILE_DFREEZE || map.GetFrontTileIndex(physical(j)) == TILE_DFREEZE;
								if(deepTile && !deep)
									break;
								if(deep)
									through |= deepTile;
								else if(j % w > 0 && j % w + 1 < w)
									through |= map.CheckPoint(center(j - 1)) && map.CheckPoint(center(j + 1));
								if(!through)
									continue;
								if(j >= w)
									approach(j - w, j);
								// A capped shaft can have a horizontal frozen run between
								// its throat and the dry takeoff. Only cross() can verify it.
								for(int step : {-1, 1})
								{
									int k = j;
									while(k % w + step >= 0 && k % w + step < w)
									{
										const int next = k + step;
										if(!frozen[next] || deep)
										{
											approach(next, k);
											break;
										}
										if(enter[next] || !movement(next, k) || map.GetTileIndex(physical(next)) == TILE_DFREEZE || map.GetFrontTileIndex(physical(next)) == TILE_DFREEZE)
											break;
										k = next;
									}
								}
							}
						}
					};
					// A frozen evil outlet can feed a vertical drop without a dry
					// landing at its mouth. Only nominate the approach; cross() must
					// still carry the tee through the teleport to a real thaw.
					if(map.TeleLayer())
					{
						for(int exit : releases)
						{
							if(depth[exit] != wave || enter[exit])
								continue;
							for(int k = exit - w; k >= 0 && !enter[k] && (frozen[k] || open[k]) && movement(k, k + w); k -= w)
							{
								if(!run.active())
									return;
								const int n = leave[k];
								if(!n || !frozen[k] || root.Collision()->TeleOuts(n - 1).size() != 1)
									continue;
								for(int inlet : arrivals[n])
								{
									if(!frozen[inlet] || !map.IsEvilTeleport(physical(inlet)))
										continue;
									int top = inlet;
									while(top >= w && frozen[top - w] && !enter[top - w] && movement(top - w, top))
										top -= w;
									if(top >= w)
										approach(top - w, top);
								}
							}
						}
					}
					shafts(deepReleases, true);
					shafts(releases, false);
					if(!q.empty())
					{
						++wave;
						continue;
					}
					// A thin wall can lead to a dead end while a wider passage
					// opens above an unfreeze tile. Find dry approaches to those
					// landing columns before expanding the generic shoreline.
					// No cost or trajectory is assigned to the frozen span.
					for(int exit : releases)
					{
						if(!run.active())
							return;
						for(int to = exit; to >= 0 && open[to] && !enter[to] && depth[to] == wave && (to == exit || movement(to, to + w)); to -= w)
						{
							for(int step : {-w, -1, 1})
							{
								int k = to;
								auto inside = [&]() { return step == -w ? k >= w : k % w + step >= 0 && k % w + step < w; };
								while(inside() && frozen[k + step] && !enter[k + step] && movement(k + step, k))
									k += step;
								if(k == to || !inside())
									continue;
								approach(k + step, k);
							}
						}
					}
					if(!q.empty())
					{
						++wave;
						continue;
					}
					// Look back from a release for upward entries and horizontal
					// flights across multiple ice strips in the same exit room.
					for(int exit : releases)
					{
						if(!run.active())
							return;
						if(depth[exit] != wave || enter[exit])
							continue;
						for(int step : {-1, 1, w})
						{
							int bands = 0;
							for(int k = exit; step == w ? k < w * (h - 1) : k % w + step >= 0 && k % w + step < w; k += step)
							{
								const int j = k + step;
								if(enter[j] || !movement(j, k))
									break;
								if(frozen[j])
								{
									bands += !frozen[k];
									continue;
								}
								if(depth[j] == wave)
									continue;
								if((bands > 1 || step == w) && frozen[k])
									approach(j, k);
								break;
							}
						}
					}
					if(!q.empty())
					{
						++wave;
						continue;
					}
					if(cursor == rim.size())
						break;
					++wave;
					const size_t last = rim.size();
					while(cursor < last)
					{
						if(!run.active())
							return;
						const int i = rim[cursor++];
						if(int n = leave[i])
						{
							for(int in : arrivals[n])
							{
								if(frozen[in])
									expose(in);
								else
									relax(in, 0.f);
							}
							arrivals[n].clear();
						}
						for(int j : {i - w, i + w, i - 1, i + 1})
						{
							if(j < 0 || j >= w * h || std::abs(i % w - j % w) + std::abs(i / w - j / w) != 1 || enter[j] || !movement(j, i))
								continue;
							if(frozen[j])
								expose(j);
							else if(open[j])
								relax(j, 0.f, i);
						}
					}
				}
				// A short tangent of the route through the next tiles, never a line to a remote exit.
				std::vector<int> step(w * h);
				for(int i = 0; i < w * h; ++i)
				{
					step[i] = i;
					if(enter[i] || !open[i] || dist[i] >= INF / 2)
						continue;
					int x = i % w, y = i / w;
					for(int dy = -1; dy <= 1; ++dy)
						for(int dx = -1; dx <= 1; ++dx)
						{
							if(x + dx < 0 || x + dx >= w || y + dy < 0 || y + dy >= h)
								continue;
							if(dx && dy && !diagonal(i + dx, i + dy * w))
								continue;
							int j = i + dx + dy * w;
							if(connects(i, j) && movement(i, j) && dist[j] < dist[step[i]])
								step[i] = j;
						}
				}
				aim.resize(w * h);
				for(int i = 0; i < w * h; ++i)
				{
					int to = step[i];
					for(int n = 1; n < 4 && step[to] != to && step[to] - to == step[i] - i; ++n)
						to = step[to];
					aim[i] = to;
				}
			}
			struct Estimate
			{
				float distance;
				vec2 flow;
			};
			Estimate estimate(const Trace &s) const
			{
				vec2 p = s.pos();
				int i = cell(p), x = i % w, y = i / w;
				if(s.pending)
					return {dist[s.pending - 1], vec2(0, 0)};
				if(frozen[i])
					return {INF, vec2(0, 0)};
				float d = INF;
				for(int dy = -1; dy <= 1; dy++)
					for(int dx = -1; dx <= 1; dx++)
					{
						if(x + dx < 0 || x + dx >= w || y + dy < 0 || y + dy >= h)
							continue;
						int j = i + dx + dy * w;
						if(!connects(i, j) || !movement(i, j) || dist[j] > dist[i] + 64.f || dist[j] >= INF / 2 || (dx && dy && !diagonal(i + dx, i + dy * w)))
							continue;
						d = std::min(d, dist[j] + distance(center(j), p));
					}
				vec2 delta = center(aim[i]) - p;
				return {d, length(delta) > .01f ? normalize(delta) : vec2(0, 0)};
			}
			bool capture(World &world, Trace &s) const
			{
				auto *c = local(world);
				if(!c || c->m_FreezeTime < 0)
					return false;
				const auto &a = *c->Core();
				if(!crossings && !trialIce && (c->m_FreezeTime || a.m_IsInFreeze || a.m_LiveFrozen || a.m_DeepFrozen))
					return false;
				if(a.m_NewHook && (!std::isfinite(a.m_HookTeleBase.x) || !std::isfinite(a.m_HookTeleBase.y) ||
							  std::abs(a.m_HookTeleBase.x) >= 1.e7f || std::abs(a.m_HookTeleBase.y) >= 1.e7f))
					return false;
				if(!std::isfinite(a.m_Pos.x) || !std::isfinite(a.m_Pos.y) || std::abs(a.m_Pos.x) >= 1.e7f || std::abs(a.m_Pos.y) >= 1.e7f ||
					c->m_Pos != a.m_Pos || c->GameLayerClipped(a.m_Pos) || !std::isfinite(a.m_Vel.x) || !std::isfinite(a.m_Vel.y) ||
					std::abs(a.m_Vel.x) > 100000.f || std::abs(a.m_Vel.y) > 100000.f ||
					!std::isfinite(a.m_HookPos.x) || !std::isfinite(a.m_HookPos.y) ||
					std::abs(a.m_HookPos.x) >= 1.e7f || std::abs(a.m_HookPos.y) >= 1.e7f ||
					!std::isfinite(a.m_HookDir.x) || !std::isfinite(a.m_HookDir.y) ||
					std::abs(a.m_HookDir.x) > 100000.f || std::abs(a.m_HookDir.y) > 100000.f ||
					!std::isfinite(c->m_PrevPos.x) || !std::isfinite(c->m_PrevPos.y) || distance(c->m_PrevPos, a.m_Pos) > 1.e6f)
					return false;
				// HandleNinja moves the core before TickDeferred sets the final
				// position. Include that extra sweep in the forbidden-zone check.
				if(!blocked.empty() && a.m_ActiveWeapon == WEAPON_NINJA && a.m_Ninja.m_CurrentMoveTime > 0 &&
					world.GameTick() > run.context.SimStartTick && touches(blocked, s.pos(), c->m_PrevPos))
					return false;
				a.Write(&s.core);
				s.jumps = a.m_JumpedTotal;
				s.jumpLimit = a.m_Jumps;
				s.rifle = run.context.UseWeapons && c->GetWeaponGot(WEAPON_LASER);
				s.jetpack = a.m_Jetpack;
				s.endless = a.m_EndlessJump;
				s.live = a.m_LiveFrozen;
				s.deep = a.m_DeepFrozen;
				s.checkpoint = c->m_TeleCheckpoint;
				s.freeze = c->m_FreezeTime;
				s.freezeStart = a.m_FreezeStart;
				// A held key, a jump from support and an actual air jump are not
				// interchangeable. Restoring the jump ends its comparison window.
				if(s.spareJump() || a.m_EndlessJump || c->m_FreezeTime || a.m_LiveFrozen)
					s.airAge = -1;
				else if(a.m_TriggeredEvents & COREEVENT_AIR_JUMP)
					s.airAge = 0;
				else if(s.airAge >= 0)
					++s.airAge;
				if(world.GameTick() > run.context.SimStartTick && c->GetAttackTick() == world.GameTick() - 1)
					++s.shots;
				s.onIce = false;
				s.prev = c->m_PrevPos;
				s.exactVel = a.m_Vel;
				s.exactHookPos = a.m_HookPos;
				s.exactHookDir = a.m_HookDir;
				// After a portal the hook range is measured from the exit, not the tee.
				// These two fields are not part of CNetObj_CharacterCore.
				s.teleHook = a.m_NewHook;
				s.hookBase = a.m_NewHook ? a.m_HookTeleBase : vec2(0, 0);
				s.pending = 0;
				const vec2 pos = s.pos();
				if(a.m_Pos != pos || pos != c->m_Pos)
					return false;
				bool validTile = false, start = false, end = false;
				auto check = [&](int i) {
					if(i < 0)
						return true;
					validTile = true;
					for(int t : {map.GetTileIndex(i), map.GetFrontTileIndex(i)})
					{
						if(t == TILE_DEATH || (!crossings && !trialIce && ice(t)))
							return false;
						s.onIce |= ice(t);
						start |= t == TILE_START;
						end |= t == TILE_FINISH;
					}
					if(map.IsCheckTeleport(i) || map.IsCheckEvilTeleport(i))
						return false;
					if(int n = map.IsTeleport(i) + map.IsEvilTeleport(i))
					{
						if(!valid[n])
							return false;
						s.pending = (grid.Extended() ? cell(map.GetPos(i)) : i) + 1;
					}
					return true;
				};
				int ids[64];
				int count = map.GetMapIndicesBuf(s.prev, pos, ids, 64);
				if(count < 0)
				{
					for(int i : map.GetMapIndices(s.prev, pos))
						if(!check(i))
							return false;
				}
				else if(count == 0)
				{
					if(!check(map.GetMapIndex(pos)))
						return false;
				}
				else
					for(int j = 0; j < count; ++j)
						if(!check(ids[j]))
							return false;
				if(touches(blocked, s.prev, pos))
					return false;
				constexpr float d = CCharacterCore::PhysicalSize() / 3.f;
				for(float x : {-d, d})
					for(float y : {-d, d})
					{
						int i = map.GetPureMapIndex(pos + vec2(x, y));
						for(int t : {map.GetTileIndex(i), map.GetFrontTileIndex(i)})
						{
							if(t == TILE_DEATH)
								return false;
							start = start || (validTile && t == TILE_START);
							end = end || (validTile && t == TILE_FINISH);
						}
					}
				const auto &ctx = run.context;
				const int tick = int((int64_t)world.GameTick() - ctx.SimStartTick + 1);
				if(start)
					s.raceFinish = -1;
				if(end && s.raceFinish < 0 && s.start >= 0 && !start)
					s.raceFinish = tick;
				if(ctx.TargetValid)
					end = distance(pos, ctx.TargetPoint) <= ctx.GoalRadius;
				else if(ctx.pCustomFinishGrid)
					end = touches(paintedFinish, s.prev, pos);
				if(start)
					s.start = tick;
				if(end && (ctx.TargetValid || ctx.pCustomFinishGrid || !start))
					s.finish = tick;
				return true;
			}
		};

		struct Control
		{
			int x = 0, y = -1000, move = 0, jump = 0, hook = 0;
			Input input() const
			{
				Input a{};
				a.m_Fire = -1;
				a.m_PlayerFlags = PLAYERFLAG_PLAYING;
				a.m_Direction = move;
				a.m_Jump = jump;
				a.m_Hook = hook;
				a.m_TargetX = x;
				a.m_TargetY = y;
				return a;
			}
		};

		struct Ray
		{
			int x, y;
			vec2 dir;
		};
		std::array<Ray, 36> rays()
		{
			std::array<Ray, 36> a;
			for(int i = 0; i < 36; i++)
			{
				float angle = i * 2.f * pi / 36;
				int x = round_to_int(1000 * std::cos(angle)), y = round_to_int(1000 * std::sin(angle));
				a[i] = {x, y, normalize(vec2(x, y))};
			}
			return a;
		}

		struct Key
		{
			std::array<int, 21> v;
			bool operator==(const Key &other) const { return v == other.v; }
		};
		struct Hash
		{
			size_t operator()(const Key &a) const
			{
				uint64_t h = 1469598103934665603ULL;
				for(int x : a.v)
					h = (h ^ uint32_t(x)) * 1099511628211ULL;
				return size_t(h);
			}
		};
		Key key(const Trace &s)
		{
			const auto &c = s.core;
			auto q = [](int x, int n) { return (int)std::floor(double(x) / n + .5); };
			bool shot = c.m_HookState > HOOK_IDLE, flying = c.m_HookState == HOOK_FLYING;
			return {{q(c.m_X, 6), q(c.m_Y, 6), q(c.m_VelX, 768), q(c.m_VelY, 768), c.m_Jumped, s.jumps, c.m_HookState,
				shot ? q(c.m_HookX - c.m_X, 8) : 0, shot ? q(c.m_HookY - c.m_Y, 8) : 0,
				flying ? q(c.m_HookDx, 32) : 0, flying ? q(c.m_HookDy, 32) : 0, flying ? c.m_HookTick / 4 : 0, s.start >= 0, s.pending,
				s.freeze, s.freezeStart, s.jumpLimit, s.checkpoint, int(s.onIce) | (s.jetpack << 1) | (s.endless << 2) | (s.live << 3) | (s.deep << 4) | (s.teleHook << 5),
				std::bit_cast<int>(s.hookBase.x), std::bit_cast<int>(s.hookBase.y)}};
		}
		// Search on the spawn side of a real gate. A runway is a free horizontal
		// stretch feeding the gate, with a vertical drop somewhere along its length.
		struct Geometry
		{
			const Field &f;
			std::vector<uint8_t> area;
			std::vector<float> altitude;
			int sign = 0;
			vec2 drop{}, gate{}, peak{};
			float quality = -INF;

			bool clear(int x, int y) const
			{
				return x >= 0 && x < f.w && y >= 0 && y < f.h && area[x + y * f.w];
			}
			bool start(int i) const
			{
				return f.map.GetTileIndex(f.physical(i)) == TILE_START || f.map.GetFrontTileIndex(f.physical(i)) == TILE_START;
			}
			std::vector<float> walk(int source, bool crossStart = false, bool reverse = false) const
			{
				const auto &cells = crossStart ? f.open : area;
				auto usable = [&](int x, int y) {
					if(x < 0 || y < 0 || x >= f.w || y >= f.h)
						return false;
					const int k = x + y * f.w;
					return cells[k] && !f.enter[k];
				};
				using Entry = std::pair<float, int>;
				std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> q;
				std::vector<float> d(area.size(), INF);
				d[source] = 0;
				q.emplace(0, source);
				while(!q.empty())
				{
					if(!f.run.active())
						break;
					auto [v, k] = q.top();
					q.pop();
					if(v != d[k])
						continue;
					int x = k % f.w, y = k / f.w;
					for(int i = -1; i <= 1; i++)
						for(int j = -1; j <= 1; j++)
						{
							if(!usable(x + i, y + j) || (i && j && !f.diagonal(k + i, k + j * f.w)))
								continue;
							int m = k + i + j * f.w;
							if(!(reverse ? f.movement(m, k) : f.movement(k, m)))
								continue;
							float n = v + (i && j ? 45.254834f : 32.f);
							if(n < d[m])
							{
								d[m] = n;
								q.emplace(n, m);
							}
						}
				}
				return d;
			}
			Geometry(const Field &field, vec2 root) : f(field), area(f.open)
			{
				std::vector<int> gates;
				for(int i = 0; i < f.w * f.h; ++i)
				{
					if(f.enter[i] || f.frozen[i])
						area[i] = 0;
					if(area[i] && start(i))
					{
						area[i] = 0;
						gates.push_back(i);
					}
				}
				if(!area[f.cell(root)])
					return;
				auto access = walk(f.cell(root));
				for(int i : gates)
				{
					if(!f.run.active())
						return;
					for(int dir : {-1, 1})
					{
						int gx = i % f.w, y = i / f.w;
						if(!clear(gx - dir, y) || access[i - dir] > 32 * 85 || f.dist[i] >= INF / 2)
							continue;
						if(gx + dir < 0 || gx + dir >= f.w || f.dist[i + dir] >= f.dist[i - dir])
							continue;
						for(int depth = 1; depth <= 96; ++depth)
						{
							int x = gx - dir * depth;
							if(!clear(x, y))
								break;
							if(depth < 8)
								continue;
							int top = y;
							while(top > 0 && y - top < 60 && clear(x, top - 1))
								--top;
							// An open sky does not imply that we can climb to the map boundary.
							int support = y;
							for(int a = std::max(x - 12, 0); a <= std::min(f.w - 1, x + 12); ++a)
								for(int b = std::max(1, top); b < support; ++b)
									if(f.map.GetTileIndex(f.physical(a + b * f.w)) == TILE_SOLID || f.map.GetFrontTileIndex(f.physical(a + b * f.w)) == TILE_SOLID)
									{
										support = b;
										break;
									}
							int goal = std::max(top + 1, support - 11);
							if(y - goal < 5 || access[x + goal * f.w] >= INF / 2)
								continue;
							float score = std::min(44, y - goal) * 2.f + std::min(depth, 28) * .45f - .003f * access[x + goal * f.w];
							if(!clear(x, y + 1))
								score -= 1.5f;
							if(!clear(x + dir, top + 1))
								score -= 1;
							if(score > quality)
							{
								quality = score;
								sign = dir;
								gate = f.center(i);
								drop = f.center(x + y * f.w);
								peak = f.center(x + goal * f.w);
							}
						}
					}
				}
				if(sign)
					altitude = walk(f.cell(peak), false, true);
			}
			Field::Estimate uphill(vec2 p) const
			{
				int k = f.cell(p), x = k % f.w, y = k / f.w;
				float h = INF;
				for(int dx = -1; dx <= 1; dx++)
					for(int dy = -1; dy <= 1; dy++)
						if(clear(x + dx, y + dy))
						{
							int i = k + dx + dy * f.w;
							h = std::min(h, altitude[i] + distance(f.center(i), p));
						}
				for(int step = 0; step < 3; step++)
				{
					int pick = k;
					x = k % f.w;
					y = k / f.w;
					for(int i = -1; i <= 1; i++)
						for(int j = -1; j <= 1; j++)
						{
							if(!clear(x + i, y + j) || (i && j && !f.diagonal(k + i, k + j * f.w)))
								continue;
							int m = k + i + j * f.w;
							if(f.movement(k, m) && altitude[m] < altitude[pick])
								pick = m;
						}
					k = pick;
				}
				vec2 delta = f.center(k) - p;
				return {h, length(delta) > 1 ? normalize(delta) : vec2(0, -1)};
			}
		};

		struct Plan
		{
			std::vector<Input> inputs;
			std::vector<Trace> path;
			int phase = 0; // whole map updates from the captured root, never input ticks
			static bool same(const Trace &a, const Trace &b)
			{
				return a.start == b.start && a.finish == b.finish && a.prev == b.prev && a.pending == b.pending && a.jumps == b.jumps &&
				       a.freeze == b.freeze && a.freezeStart == b.freezeStart && a.jumpLimit == b.jumpLimit && a.onIce == b.onIce && a.shots == b.shots &&
				       a.rifle == b.rifle && a.jetpack == b.jetpack && a.endless == b.endless && a.live == b.live && a.deep == b.deep && a.checkpoint == b.checkpoint && a.airAge == b.airAge &&
				       a.exactVel == b.exactVel && a.exactHookPos == b.exactHookPos && a.exactHookDir == b.exactHookDir &&
				       a.teleHook == b.teleHook && a.hookBase == b.hookBase &&
				       a.raceFinish == b.raceFinish && !std::memcmp(&a.core, &b.core, sizeof(a.core));
			}
			bool replay(World &w, const Field &f) const
			{
				if(inputs.size() + 1 != path.size())
					return false;
				w.AdvanceMapPhase(phase);
				Trace s;
				for(size_t i = 0; i < path.size(); ++i)
				{
					if(i && !f.run.step(w, inputs[i - 1]))
						return false;
					if(!f.capture(w, s) || !same(s, path[i]))
						return false;
				}
				return true;
			}
		};
		// Find separated chutes that can feed the same runway. An overhanging
		// spawn floor may hide a broad shaft with only one free column at its end.
		struct Shaft
		{
			int column, top, bottom, reach;
			float access, score;
		};
		std::vector<Shaft> alternatives(const Geometry &g, vec2 root)
		{
			if(!g.sign)
				return {};
			auto &f = g.f;
			const int gate = f.cell(g.gate), gx = gate % f.w, y = gate / f.w;
			const auto d = g.walk(f.cell(root));
			std::vector<Shaft> directions;
			bool group = false;
			for(int i = 1; i <= 96; ++i)
			{
				int x = gx - g.sign * i;
				if(!g.clear(x, y))
					break;
				int top = y;
				while(top > 0 && g.clear(x, top - 1) && y - top < 55)
					--top;
				if(i < 8 || y - top < 12)
				{
					group = false;
					continue;
				}
				// A hook can bend a drop only with enough space to brake. Estimate
				// a turn radius from the available run, limiting the requested climb.
				int height = std::min(y - top - 1, std::min(44, 2 * i + 4));
				int goal = y - height;
				float cost = d[x + goal * f.w];
				if(cost >= INF / 2)
				{
					group = false;
					continue;
				}
				float rank = height - .003f * cost + .1f * std::min(24, i);
				Shaft option{x, goal, y, i, cost, rank};
				if(!group)
					directions.push_back(option);
				else if(rank > directions.back().score)
					directions.back() = option;
				group = true;
			}
			auto a = std::remove_if(directions.begin(), directions.end(), [&](const Shaft &s) {
				return std::abs(s.column - f.cell(g.drop) % f.w) < 8 || s.bottom - s.top < 14;
			});
			directions.erase(a, directions.end());
			std::sort(directions.begin(), directions.end(), [](const Shaft &a, const Shaft &b) { return a.score > b.score; });
			return directions;
		}
		Geometry variant(const Geometry &g, const Shaft &s)
		{
			auto result = g;
			result.drop = g.f.center(s.column + g.f.w * s.bottom);
			result.peak = g.f.center(s.column + g.f.w * s.top);
			result.quality = s.score;
			result.altitude = g.walk(g.f.cell(result.peak), false, true);
			return result;
		}
		namespace Window
		{
			// Look for a shorter crossing within the same dry component, without
			// replacing any dry edges. Rank trials by the arc they could skip;
			// only the actual race clock can replace the incumbent.
			struct Bypass
			{
				int entry = -1, exit = -1, begin = -1;
				float gain = 0.f;

				static void find(const Field &f, const Plan &path, int keep, std::vector<Bypass> &choices)
				{
					const int n = int(path.inputs.size());
					const int start = std::max(keep, path.path.back().start);
					if(start >= n)
						return;
					std::vector<float> arc(n + 1);
					std::vector<int> near(f.dist.size(), -1);
					bool armed = false;
					for(int t = start; t <= n; ++t)
					{
						const auto &s = path.path[t];
						if(t > start)
							arc[t] = arc[t - 1] + distance(s.pos(), path.path[t - 1].pos());
						if(s.onIce || s.immobilized() || s.pending)
							continue;
						armed |= s.rifle;
						near[f.cell(s.pos())] = t;
					}
					auto nearest = [&](int cell) {
						int best = -1;
						float range = 320.f;
						for(int y = std::max(0, cell / f.w - 10); y <= std::min(f.h - 1, cell / f.w + 10); ++y)
							for(int x = std::max(0, cell % f.w - 10); x <= std::min(f.w - 1, cell % f.w + 10); ++x)
							{
								const int i = y * f.w + x, t = near[i];
								if(t < 0 || f.level(i) != f.level(cell))
									continue;
								const float d = distance(path.path[t].pos(), f.center(cell));
								if(d < range)
								{
									range = d;
									best = t;
								}
							}
						return best;
					};
					for(int target = 0; target < f.w * f.h; ++target)
					{
						if((target & 4095) == 0 && !f.run.active())
							return;
						if(!f.open[target] || f.enter[target] || f.dist[target] >= INF / 2)
							continue;
						const bool pad = f.unfreeze(target);
						if(!pad && !armed)
							continue;
						for(int step : {-f.w, f.w, -1, 1})
						{
							int i = target;
							bool ice = false;
							for(;;)
							{
								if((step == 1 && i % f.w == f.w - 1) || (step == -1 && i % f.w == 0) ||
									(step == f.w && i >= f.w * (f.h - 1)) || (step == -f.w && i < f.w))
									break;
								const int k = i + step;
								if(f.enter[k] || (!ice && !pad && !f.frozen[k]) || !f.movement(k, i))
									break;
								if(f.frozen[k])
								{
									if(f.map.GetTileIndex(f.physical(k)) != TILE_FREEZE && f.map.GetFrontTileIndex(f.physical(k)) != TILE_FREEZE)
										break;
									ice = true;
									i = k;
									continue;
								}
								if(!f.open[k] || f.level(k) != f.level(target) || f.dist[k] >= INF / 2)
									break;
								if(!ice)
								{
									i = k;
									continue;
								}
								const float span = distance(f.center(k), f.center(target));
								if(f.dist[k] <= f.dist[target] + span)
									break;
								const int a = nearest(k), b = nearest(target);
								if(a < start || b <= a || (!pad && !path.path[a].rifle))
									break;
								const float saving = arc[b] - arc[a] - distance(path.path[a].pos(), f.center(k)) - span - distance(f.center(target), path.path[b].pos());
								if(saving <= 0)
									break;
								int from = a;
								while(from > start && arc[a] - arc[from] < 512.f && !path.path[from - 1].immobilized() && !path.path[from - 1].pending && !path.path[from - 1].onIce && (pad || path.path[from - 1].rifle))
									--from;
								if(f.level(f.cell(path.path[from].pos())) == f.level(k))
									choices.push_back({k, target, from, saving});
								break;
							}
						}
					}
				}

				bool overlaps(const Field &f, const Bypass &other) const
				{
					return distance(f.center(entry), f.center(other.entry)) < 192.f && distance(f.center(exit), f.center(other.exit)) < 192.f;
				}

				// Group parallel openings before ordering them along the race. Arc
				// savings select trials, never the winner of a race.
				static std::vector<Bypass> openings(const Field &f, const Plan &path, int keep)
				{
					std::vector<Bypass> choices, groups;
					find(f, path, keep, choices);
					auto value = [&](const Bypass &cut) { return cut.gain / distance(f.center(cut.entry), f.center(cut.exit)); };
					std::stable_sort(choices.begin(), choices.end(), [&](const auto &a, const auto &b) { return value(a) > value(b); });
					for(const auto &cut : choices)
					{
						if(!f.run.active())
							return {};
						auto same = std::find_if(groups.begin(), groups.end(), [&](const auto &other) { return cut.overlaps(f, other); });
						if(same == groups.end())
							groups.push_back(cut);
						else if(f.unfreeze(cut.exit) && !f.unfreeze(same->exit))
							*same = cut;
					}
					std::stable_sort(groups.begin(), groups.end(), [](const auto &a, const auto &b) { return a.begin < b.begin; });
					return groups;
				}
			};

			// Compare the cost of reaching each supply with the length of the
			// race left to exploit it. A detour entirely before Start costs no
			// race ticks. This decision needs no previous run or recorded inputs.
			struct Opportunity
			{
				int weapon = -1, cell = -1;
				bool beforeStart = false;
				float value = 0;

				void choose(World &w, const Geometry &geometry, const Trace &s)
				{
					const auto &f = geometry.f;
					const int from = f.cell(s.pos());
					std::vector<float> open, spawn;
					for(auto *e = w.FindFirst(World::ENTTYPE_PICKUP); e; e = e->TypeNext())
					{
						const auto *p = static_cast<CPickup *>(e);
						const bool ninja = p->Type() == POWERUP_NINJA;
						const int id = ninja ? WEAPON_NINJA : p->Subtype();
						if((!ninja && (p->Type() != POWERUP_WEAPON || (id != WEAPON_SHOTGUN && id != WEAPON_GRENADE && id != WEAPON_LASER))) || p->InDDNetTile() ||
							local(w)->GetWeaponGot(id) || local(w)->GetWeaponGot(WEAPON_GRENADE))
							continue;
						const int k = f.cell(p->GetPos());
						if(!geometry.area[k] || f.dist[k] >= INF / 2)
							continue;
						if(open.empty())
						{
							open = geometry.walk(from, true);
							if(s.start < 0 && geometry.sign && geometry.area[from])
								spawn = geometry.walk(from);
						}
						const bool before = !spawn.empty() && spawn[k] < INF / 2;
						const float detour = before ? .015f * spawn[k] : std::max(0.f, open[k] + f.dist[k] - f.dist[from]);
						const float saving = (id == WEAPON_GRENADE ? .18f : .09f) * f.dist[k] - detour;
						if(saving > value && (id != WEAPON_LASER || f.crossings))
							*this = {id, k, before, saving};
					}
				}

				// A dry walk from spawn cannot see through a forced flight. Search
				// backwards from each pickup to a controllable point on a later bank.
				// Field distances reset at each crossing; the verified suffix, not
				// the distance to the next bank, tells us how much race is left.
				int downstream(const Geometry &geometry, const Plan &plan, int first, const std::vector<int> &tried, int only = -1)
				{
					const auto &f = geometry.f;
					const int last = int(plan.inputs.size());
					int begin = last;
					for(auto *e = f.run.context.pBaseWorld->FindFirst(World::ENTTYPE_PICKUP); e && f.run.active(); e = e->TypeNext())
					{
						const auto *p = static_cast<CPickup *>(e);
						const int id = p->Subtype();
						if(p->Type() != POWERUP_WEAPON || (id != WEAPON_SHOTGUN && id != WEAPON_GRENADE) || p->InDDNetTile() || (only >= 0 && id != only))
							continue;
						const int k = f.cell(p->GetPos());
						if(!f.open[k] || f.enter[k] || f.dist[k] >= INF / 2 || std::find(tried.begin(), tried.end(), k) != tried.end())
							continue;
						const auto access = geometry.walk(k, true, true);
						if(access[f.cell(plan.path.front().pos())] < INF / 2)
							continue;
						int closest = -1;
						float best = INF;
						for(int i = first; i < last; ++i)
						{
							const auto &s = plan.path[i];
							const int j = f.cell(s.pos());
							if(s.pending || s.onIce || s.immobilized() || f.level(j) != f.level(k) || access[j] >= INF / 2)
								continue;
							const float d = access[j] + distance(s.pos(), f.center(j));
							if(d < best)
							{
								best = d;
								closest = i;
							}
						}
						if(closest < 0)
							continue;
						const float detour = std::max(0.f, best + f.dist[k] - f.dist[f.cell(plan.path[closest].pos())]);
						const float saving = (id == WEAPON_GRENADE ? .18f : .09f) * float(last - closest) * 15.f - detour;
						if(saving <= 0.f)
							continue;
						float lead = 0.f;
						while(closest > first && lead < 512.f)
						{
							const auto &s = plan.path[closest - 1];
							if(s.pending || s.onIce || s.immobilized() || access[f.cell(s.pos())] >= INF / 2)
								break;
							lead += distance(s.pos(), plan.path[closest].pos());
							--closest;
						}
						if(closest < begin || (closest == begin && saving > value))
						{
							begin = closest;
							*this = {id, k, false, saving};
						}
					}
					return begin;
				}
			};

			struct Load
			{
				int owned = 0, active = -1, reload = 0, attack = 0, fire = 0, since = -1;
				int wanted = 0, bounce = -1;
				vec2 origin{}, dir{};
				vec2 wall{}, beam{};
				int ninjaStart = 0, dashTicks = 0, oldSpeed = 0, previous = -1;
				vec2 dashDir{};
				int bounces = 0;
				float energy = 0;
				bool has(int weapon) const { return (owned & (1 << weapon)) != 0; }
				bool dualBoost(const Run &run) const
				{
					return has(WEAPON_SHOTGUN) && has(WEAPON_GRENADE) && !run.context.LivePrefix && !run.context.TargetValid && !run.context.pCustomFinishGrid;
				}
				bool operator==(const Load &) const = default;
				static Load read(World &w)
				{
					auto *tee = local(w);
					if(!tee)
						return {};
					Load a;
					for(int id : {WEAPON_GRENADE, WEAPON_SHOTGUN, WEAPON_LASER, WEAPON_NINJA})
						if(tee->GetWeaponGot(id))
							a.owned |= 1 << id;
					a.active = tee->GetActiveWeapon();
					if(a.active == WEAPON_NINJA && a.has(WEAPON_NINJA))
					{
						const auto &ninja = tee->Core()->m_Ninja;
						a.ninjaStart = ninja.m_ActivationTick;
						a.previous = tee->GetLastWeapon();
						if(ninja.m_CurrentMoveTime > 0)
						{
							a.dashTicks = ninja.m_CurrentMoveTime;
							a.oldSpeed = ninja.m_OldVelAmount;
							a.dashDir = ninja.m_ActivationDir;
						}
					}
					a.reload = tee->GetReloadTimer();
					a.attack = tee->GetAttackTick();
					a.fire = tee->GetLatestInput().m_Fire & 63;
					a.wanted = tee->GetLatestInput().m_WantedWeapon;
					for(auto *ent = w.FindFirst(World::ENTTYPE_PROJECTILE); ent; ent = ent->TypeNext())
					{
						auto *p = static_cast<CProjectile *>(ent);
						if(p->GetOwner() != w.m_LocalClientId || p->GetType() != WEAPON_GRENADE)
							continue;
						a.since = p->GetStartTick();
						a.origin = ent->GetPos();
						a.dir = p->GetDirection();
					}
					for(auto *ent = w.FindFirst(World::ENTTYPE_LASER); ent; ent = ent->TypeNext())
					{
						auto *p = static_cast<CLaser *>(ent);
						if(p->GetOwner() != w.m_LocalClientId || p->GetEnergy() < 0)
							continue;
						a.bounce = p->GetEvalTick();
						a.wall = p->GetPos();
						a.beam = p->GetDir();
						a.bounces = p->GetBounces();
						a.energy = p->GetEnergy();
					}
					return a;
				}
			};
			struct Fan
			{
				static Ray aim(vec2 dir)
				{
					if(length(dir) < .01f)
						dir = vec2(0, -1);
					dir = normalize(dir);
					int x = round_to_int(1000 * dir.x), y = round_to_int(1000 * dir.y);
					return {x, y, normalize(vec2(x, y))};
				}
				static vec2 turn(vec2 d, float sine)
				{
					return d * std::sqrt(1.f - sine * sine) + vec2(-d.y, d.x) * sine;
				}
				// For each perpendicular wall direction the aim is determined by the
				// reflected target. The cast is only a prefilter; it cannot give velocity.
				static bool reflect(const CCollision &map, vec2 a, vec2 b, vec2 wish, float reach, Ray &winner)
				{
					// A rifle needs a hit, not a shotgun impulse in a particular direction.
					const bool rifle = wish == vec2(0, 0);
					float best = rifle ? -1.f : .55f;
					for(vec2 axis : {vec2(1, 0), vec2(-1, 0), vec2(0, 1), vec2(0, -1)})
					{
						float d = dot(b - a, axis);
						float front = std::max(dot(a, axis), dot(b, axis));
						for(float wall = (std::floor(front / 32.f) + 1) * 32.f; wall - front < reach * .5f; wall += 32.f)
						{
							float gap = wall - front + std::max(0.f, -d);
							vec2 image = b + axis * (2 * gap), u = image - a;
							if(length(u) > reach + 8)
								break;
							vec2 reflection = a + u * ((wall - dot(a, axis)) / dot(u, axis));
							if(!map.CheckPoint(reflection + axis * 2.f) || map.CheckPoint(reflection - axis * 2.f))
								continue;
							if(distance(reflection, b) < 16 || dot(normalize(reflection - b), wish) < best - .05f)
								continue;
							auto ray = Fan::aim(u);
							vec2 col, point;
							if(map.IntersectLineTeleWeapon(a, a + ray.dir * reach, &col, &point) <= 0)
								continue;
							vec2 v = ray.dir * 4.f;
							map.MovePoint(&point, &v, 1.f, nullptr);
							float left = reach - distance(point, a);
							if(left < 1 || distance(point, b) < 16 || dot(b - point, v) <= 0)
								continue;
							vec2 end;
							map.IntersectLineTeleWeapon(point, point + normalize(v) * left, &col, &end);
							auto line = end - point;
							float f = std::clamp(dot(b - point, line) / std::max(1.f, dot(line, line)), 0.f, 1.f);
							if(distance(point + line * f, b) > 20.f)
								continue;
							if(rifle)
							{
								winner = ray;
								return true;
							}
							float alignment = dot(normalize(point - b), wish);
							if(alignment > best)
							{
								winner = ray;
								best = alignment;
							}
						}
					}
					return best > .55f;
				}
			};

			struct TrialKey
			{
				Key motion;
				Load gun;
				bool operator==(const TrialKey &) const = default;
			};
			struct KeyHash
			{
				size_t operator()(const TrialKey &entry) const
				{
					size_t h = Hash{}(entry.motion);
					auto &a = entry.gun;
					for(int x : {a.owned, a.active, a.reload, a.attack, a.fire, a.since, a.wanted, a.bounce, a.ninjaStart, a.dashTicks, a.oldSpeed, a.previous, a.bounces})
						h = (h ^ uint32_t(x)) * 1099511628211ULL;
					for(float x : {a.origin.x, a.origin.y, a.dir.x, a.dir.y, a.wall.x, a.wall.y, a.beam.x, a.beam.y, a.dashDir.x, a.dashDir.y, a.energy})
						h = (h ^ (x == 0 ? 0u : std::bit_cast<unsigned>(x))) * 1099511628211ULL;
					return h;
				}
			};

			struct Finished
			{
				Plan path;
				std::vector<Load> journal;
			};

			struct Burst
			{
				struct Aim
				{
					Ray ray;
					vec2 impulse;
					float merit;
				};
				static std::vector<Ray> grenadeAims(const CCollision &map, const std::array<Ray, 36> &fan, const Trace &s, vec2 wish, const CTuningParams &tu, int hz)
				{
					const vec2 pos = s.pos(), v = s.vel();
					std::vector<Aim> aims;
					aims.reserve(36);
					for(const auto &ray : fan)
					{
						vec2 from = pos + ray.dir * 21.f, prev = from, hit;
						for(int j = 1; j <= 6; ++j)
						{
							vec2 q = CalcPos(from, ray.dir, tu.m_GrenadeCurvature, tu.m_GrenadeSpeed, j / float(hz));
							if(!map.IntersectLine(prev, q, &hit, nullptr))
							{
								prev = q;
								continue;
							}
							vec2 d = pos + v * float(j - 1) - hit;
							float r = length(d);
							if(r < 1 || r > 120)
								break;
							vec2 impulse = normalize(d) * (2.f * float(tu.m_ExplosionStrength) * std::clamp((135.f - r) / 87.f, 0.f, 1.f));
							auto lateral = vec2(-wish.y, wish.x);
							float along = dot(impulse, wish), drift = std::abs(dot(v + impulse, lateral)) - std::abs(dot(v, lateral));
							float score = along - .52f * drift - .13f * j;
							if(score > .3f)
								aims.push_back({ray, impulse, score});
							break;
						}
					}
					std::stable_sort(aims.begin(), aims.end(), [](auto &l, auto &r) { return l.merit > r.merit; });
					std::vector<vec2> tried;
					std::vector<Ray> result;
					for(auto &pick : aims)
					{
						if(std::any_of(tried.begin(), tried.end(), [&](vec2 x) { return distance(x, pick.impulse) < 2.f; }))
							continue;
						tried.push_back(pick.impulse);
						result.push_back(pick.ray);
						if(tried.size() == 4)
							break;
					}
					return result;
				}
			};
			// A guide contains no controls, velocity samples or simulated clocks. A
			// portal ends a guide: only the actual exit world can start the next one.
			struct Course
			{
				const Field &f;
				const Plan &ref;
				const std::vector<float> &cost;
				const Geometry *launch = nullptr;
				int pickup = -1;
				int jumpGoal = 0;
				bool upgraded(const Trace &s) const
				{
					return jumpGoal > 0 && (s.endless || s.jumpLimit >= jumpGoal);
				}
				bool climb = false, portal = false;
				int finish = 0;
				std::vector<vec2> points;
				bool frontier = false;
				int bypass = -1;
				int via = -1;
				bool approach = false;

				Course(const Field &field, const Plan &path, const std::vector<float> &distance) : f(field), ref(path), cost(distance) {}

				const Trace &at(int i) const { return ref.path[std::clamp(i, 0, finish)]; }
				vec2 pos(int i) const { return points.empty() ? at(i).pos() : points[std::clamp(i, 0, finish)]; }
				vec2 velocity(int i) const
				{
					if(points.empty())
						return at(i).vel();
					const vec2 d = pos(i + 4) - pos(i - 4);
					return length(d) > 1.f ? normalize(d) * 15.f : vec2(0, 0);
				}
				bool clear(vec2 from, vec2 to) const
				{
					// Match the native anti-skip sampling, including both endpoints.
					// Dry endpoints alone do not prove that a bend avoids a freeze wall.
					const float len = distance(from, to);
					const int steps = int(len) + 1;
					for(int i = 0; i <= steps; ++i)
					{
						const int k = f.cell(mix(from, to, len > 0 ? std::min(1.f, i / len) : 0.f));
						if(!f.open[k] || (f.enter[k] && k != f.cell(to)))
							return false;
					}
					return true;
				}

				bool smooth(std::vector<vec2> &line, bool steeringOnly) const
				{
					for(int iteration = 0; iteration < 22; ++iteration)
					{
						if(!f.run.active())
							return false;
						for(int i = 1; i < finish; ++i)
						{
							vec2 p = mix(line[i - 1], line[i + 1], .5f);
							for(vec2 axis : {vec2(1, 0), vec2(0, 1)})
							{
								float offset = 0;
								for(float side : {-1.f, 1.f})
									for(int r = 8; r <= 56; r += 8)
										if(!f.open[f.cell(p + axis * (side * r))] || f.frozen[f.cell(p + axis * (side * r))])
										{
											offset -= side * (64 - r);
											break;
										}
								p += axis * (.12f * offset);
							}
							if(f.enter[f.cell(p)] || !f.moveClear(line[i - 1], p) || !f.moveClear(p, line[i + 1]))
								continue;
							// Steering samples can anticipate a bend independently. They
							// are not connected by traversable edges or used for playback.
							if(steeringOnly ? f.open[f.cell(p)] && f.open[f.cell(mix(p, line[i], .5f))] :
									  clear(line[i], p) && clear(line[i - 1], p) && clear(p, line[i + 1]))
								line[i] = p;
						}
					}
					return true;
				}
				// Keep the pickup inside the beam until it clears the bend. The
				// continuation follows the race field, not the cost to the pickup.
				void extendPickup(int supply)
				{
					const int atPickup = int(points.size()) - 1;
					int k = supply;
					for(int i = 0; i < 10; ++i)
					{
						int next = k;
						float best = INF;
						for(int y = -1; y <= 1; ++y)
							for(int x = -1; x <= 1; ++x)
							{
								if(k % f.w + x < 0 || k % f.w + x >= f.w || k / f.w + y < 0 || k / f.w + y >= f.h)
									continue;
								const int j = k + x + y * f.w;
								if(f.enter[j] || !f.connects(k, j) || f.dist[j] >= f.dist[k] || !f.movement(k, j) || (x && y && !f.diagonal(k + x, k + y * f.w)))
									continue;
								const float d = f.dist[j] + (x && y ? 45.254834f : 32.f);
								if(d < best)
								{
									best = d;
									next = j;
								}
							}
						if(next == k)
							break;
						points.push_back(mix(points.back(), f.center(next), .5f));
						points.push_back(f.center(next));
						k = next;
					}
					if(int(points.size()) - atPickup > 9 && distance(f.center(supply), f.center(k)) > 128.f)
						via = atPickup;
					else
						points.resize(atPickup + 1);
				}

				bool trace(std::vector<vec2> *steering = nullptr)
				{
					const auto &s = ref.path.back();
					points.push_back(s.pos());
					int k = s.pending ? s.pending - 1 : f.cell(s.pos());
					if(f.crossings && (s.immobilized() || s.onIce || s.pending))
					{
						points.push_back(s.pos());
						finish = 1;
						return true;
					}
					vec2 heading = s.vel();
					if(length(heading) > 1.f)
						heading = normalize(heading);
					while(cost[k] > 0 && !f.enter[k])
					{
						if(!f.run.active() || points.size() >= INT_MAX / 4)
							return false;
						int next = k;
						float best = INF;
						for(int y = -1; y <= 1; ++y)
							for(int x = -1; x <= 1; ++x)
							{
								if(k % f.w + x < 0 || k % f.w + x >= f.w || k / f.w + y < 0 || k / f.w + y >= f.h)
									continue;
								int j = k + x + y * f.w;
								if(cost[j] >= cost[k] || !f.moveClear(points.back(), f.center(j)) || (pickup < 0 && !climb && !f.connects(k, j)) ||
									(x && y && !f.diagonal(k + x, k + y * f.w)))
									continue;
								vec2 d(x, y);
								float priority = cost[j] + length(d) * 32.f - dot(normalize(d), heading) * 3.f;
								if(priority < best)
								{
									best = priority;
									next = j;
								}
							}
						if(next == k)
							return false;
						heading = normalize(f.center(next) - f.center(k));
						k = next;
						vec2 p = f.center(k);
						vec2 middle = mix(points.back(), p, .5f);
						if(f.frozen[f.cell(middle)])
							middle = mix(points.back(), p, .49f);
						points.push_back(middle);
						points.push_back(p);
					}
					portal = f.enter[k] != 0;
					if(pickup == WEAPON_LASER && !portal && f.dist[k] < INF / 2)
						extendPickup(k);
					if(points.size() == 1)
						points.push_back(f.center(k));
					frontier = &cost == &f.dist && f.crossings && f.shore[k] >= 0;
					if(!portal && !frontier && f.run.context.TargetValid && pickup < 0 && !climb && clear(points.back(), f.run.context.TargetPoint))
						points.back() = f.run.context.TargetPoint;
					finish = int(points.size()) - 1;
					if(steering && !portal && !f.crossings)
					{
						*steering = points;
						if(!smooth(*steering, true))
							return false;
					}
					if(!smooth(points, false))
						return false;
					if(frontier)
					{
						// Stop just short of the boundary. Only a native simulation
						// from a real parent can extend the path past this point.
						points.push_back(mix(f.center(k), f.center(f.shore[k]), .46f));
						++finish;
					}
					return true;
				}
			};

			// Compete on the actual arrival tick, including the flight of a hook.
			// The same action set and world reduction run from spawn and on retakes.
			struct Retake
			{
				static constexpr int Reach = 5;
				static constexpr int FanPhases = 3;
				static constexpr int FineAimPass = 3;
				struct Thaw
				{
					int hint = -1;
					float score = INF, guard = INF;
				};
				struct State
				{
					int id, hint;
					Trace s;
					std::unique_ptr<World> world;
					Thaw thaw{};
				};
				struct Proposal
				{
					const State *parent;
					Input input;
					int count = 0, hint = 0;
					float score = 0, guard = 0, side = 0;
					Trace end;
					Load gun;
					int coast = 0;
					Thaw thaw{};
					bool splitFlight = false;
				};
				struct Edge
				{
					int prev, count;
					Input input;
					int slot = -1;
					size_t sample = 0;
				};
				// Only surviving edges need geometry. Capture every tick of a hold
				// during the existing admission replay, including new hook grabs.
				struct Sample
				{
					vec2 pos, hook;
					static Sample read(const Trace &s, int previousHook)
					{
						const bool grab = previousHook != HOOK_GRABBED && s.core.m_HookState == HOOK_GRABBED;
						return {s.pos(), grab ? s.exactHookPos : s.pos()};
					}
				};
				struct Layer
				{
					std::vector<State> beam;
					std::vector<State> shots;
					std::vector<Proposal> pending;
				};
				struct Station
				{
					vec2 x, f, side;
					float lo, hi, arc;
					float dryLo, dryHi;
					int dryUntil;
				};
				using Pad = Surfaces::Pad;
				using Floor = Surfaces::Floor;

				Course c;
				Run &run;
				const int pass;
				const bool weapons;
				int width;
				int retry = 0;
				int launchDir = 0;
				int phase = c.ref.phase;
				enum class Variation
				{
					Standard,
					Flight,
					Angle,
					Pace,
					Combined,
				};
				Variation variation = Variation::Standard;
				Proposal crossing{};
				int crossingParent = -1, closeAt = INT_MAX;
				float crossingScore = INF;
				const std::array<Ray, 36> fan = rays();
				std::vector<Station> stations;
				const std::vector<std::vector<Floor>> *floors = nullptr;
				std::vector<std::vector<Pad>> targets;
				// Parent pointers stay live until the last possible arrival (Reach).
				std::vector<Layer> calendar;
				std::vector<Edge> history;
				std::vector<Sample> samples;
				const bool drawing;
				std::vector<Proposal> jobs;
				std::vector<std::unique_ptr<World>> spare;

				Retake(Course line, int iteration, int size) :
					c(std::move(line)), run(c.f.run), pass(iteration), weapons(run.context.UseWeapons), width(size), calendar(Reach + 1), drawing(run.visual || (run.context.pOwner && run.context.InfoRunId)) {}

				std::unique_ptr<World> acquire()
				{
					if(spare.empty())
						return std::make_unique<World>();
					auto w = std::move(spare.back());
					spare.pop_back();
					return w;
				}
				std::unique_ptr<World> copy(const World &from)
				{
					auto w = acquire();
					if(!run.restore(*w, from))
						run.failed = true;
					return w;
				}
				bool support(const Trace &s) const
				{
					return !(s.core.m_Jumped & 1) && c.f.map.IsOnGround(s.pos(), CCharacterCore::PhysicalSize());
				}
				bool prepare()
				{
					float arc = 0.f;
					stations.reserve(c.finish + 1);
					for(int t = 0; t <= c.finish; ++t)
					{
						if((t & 127) == 0 && !run.active())
							return false;
						if(t)
							arc += distance(c.pos(t), c.pos(t - 1));
						vec2 dir = c.pos(t + 5) - c.pos(t - 5);
						if(length(dir) < 1)
							dir = c.pos(t + 1) - c.pos(t - 1);
						vec2 f = length(dir) > 0 ? normalize(dir) : vec2(1, 0);
						vec2 n(-f.y, f.x);
						const bool dry = !c.f.frozen[c.f.cell(c.pos(t))];
						auto edge = [&](int sign, float &clearance) {
							int free = 288;
							for(int d = 2; d <= 288; d += 2)
							{
								int k = c.f.cell(c.pos(t) + n * float(sign * d));
								if(dry && c.f.frozen[k])
									free = std::min(free, d - 1);
								if(!c.f.open[k] || c.f.enter[k])
								{
									clearance = float(sign * std::min(free, d - 1));
									return float(sign * (d - 1));
								}
							}
							clearance = float(sign * free);
							return 288.f * sign;
						};
						Station m{c.pos(t), f, n, 0, 0, arc, 0, 0, dry ? c.finish + 1 : t};
						m.lo = edge(-1, m.dryLo);
						m.hi = edge(1, m.dryHi);
						stations.push_back(m);
					}
					for(int t = c.finish - 1; t >= 0; --t)
						stations[t].dryUntil = std::min(stations[t].dryUntil, stations[t + 1].dryUntil);
					const auto *surface = c.f.surfaces();
					if(!surface)
						return false;
					floors = &surface->columns;
					const auto &rows = surface->rows;
					targets.resize(c.finish + 1);
					for(int t = 0; t + 6 < c.finish; ++t)
					{
						if((t & 127) == 0 && !run.active())
							return false;
						if(std::abs(stations[t].f.x) < .36f)
							continue;
						int d = stations[t].f.x > 0 ? 1 : -1;
						vec2 base = c.pos(t);
						float end = base.x;
						for(int j = t; j <= c.finish && stations[j].arc - stations[t].arc < 900; ++j)
						{
							if(stations[j].f.x * d < -.05f)
								break;
							if((c.pos(j).x - end) * d > 0)
								end = c.pos(j).x;
						}
						for(int y = std::max(3, int(base.y - c.f.grid.m_Origin.y) / 32 - 5); y < c.f.h && c.f.grid.m_Origin.y + y * 32 - 17 <= base.y + 305; ++y)
							for(const auto &pad : rows[y])
							{
								if(pad.y < base.y - 164 || pad.x0 > std::max(end, base.x) + 120 || pad.x1 < std::min(end, base.x) - 120)
									continue;
								float px = std::clamp(base.x, pad.x0, pad.x1);
								int at = t;
								while(at < c.finish && d * (px - c.pos(at).x) > 0 && stations[at].arc - stations[t].arc < 910)
									++at;
								vec2 point(px, pad.y);
								if(distance(point, c.pos(at)) > 287.f)
									continue;
								int step = 1;
								while(step < 10 && c.f.open[c.f.cell(mix(c.pos(at), point, step * .1f))])
									++step;
								if(step == 10)
									targets[t].push_back(pad);
							}
					}
					return true;
				}

				void add(const State &p, Control u, int fire = -1)
				{
					auto &o = jobs.emplace_back();
					o.parent = &p;
					o.input = u.input();
					o.input.m_Fire = fire;
				}
				void propose(const State &p)
				{
					const Trace &s = p.s;
					bool idle = s.core.m_HookState == HOOK_IDLE;
					bool jump = !(s.core.m_Jumped & 1) && (!(s.core.m_Jumped & 2) || support(s));
					const int t = p.hint;
					const vec2 pos = s.pos(), vel = s.vel();
					const int steer = pass ? c.ref.inputs[std::min(c.finish - 1, t)].m_Direction : (c.pos(t + 5).x > pos.x ? 1 : -1);
					const int d = std::abs(vel.x) >= 4 ? (vel.x > 0 ? 1 : -1) : (c.velocity(t + 4).x > 0 ? 1 : -1);
					// A portal takes its exit direction from the input on the transfer
					// tick, which can be in the next action after a split flight.
					const bool flying = c.f.hookPortals && s.core.m_HookState == HOOK_FLYING;
					const auto &previous = local(*p.world)->GetLatestInput();
					const int x = flying ? previous.m_TargetX : 0;
					const int y = flying ? previous.m_TargetY : -1000;
					for(int k : {d, 0, -d})
					{
						add(p, {0, -1000, k, 0, 0});
						if(!idle)
							add(p, {x, y, k, 0, 1});
						if(jump)
						{
							add(p, {0, -1000, k, 1, 0});
							if(!idle)
								add(p, {x, y, k, 1, 1});
						}
					}
					if(!idle)
						return;
					const auto &tu = local(*p.world)->Core()->m_Tuning;
					auto hookTarget = [&](vec2 from, vec2 direction, vec2 &point) {
						int number = 0;
						const int tile = c.f.map.IntersectLineTeleHookFast(from + direction * 42.f, from + direction * float(tu.m_HookLength), &point, nullptr, c.f.hookPortals ? &number : nullptr);
						return tile && tile != TILE_NOHOOK && (tile != TILE_TELEINHOOK || c.f.valid[number]);
					};
					auto aim = [&](Ray r, int move) {
						vec2 point;
						if(hookTarget(pos, r.dir, point))
							add(p, {r.x, r.y, move, 0, 1});
					};
					const int step = c.climb || retry || (!pass && c.launch && s.start < 0) ? 2 : FanPhases;
					for(int j = int((int64_t(p.id) + 1 + pass + retry) % step); j < 36; j += step)
					{
						if(variation == Variation::Angle || variation == Variation::Combined)
							aim(Fan::aim(Fan::turn(fan[j].dir, variation == Variation::Angle ? .08726646f : -.04363323f)), d);
						else
							aim(fan[j], d);
						if(step == 2 && (d != steer || c.climb || retry))
							aim(fan[j], -d);
					}
					for(int j = 0; pass && j < 4 && t + j < c.finish; ++j)
					{
						const auto &u = c.ref.inputs[t + j];
						if(u.m_Hook && c.at(t + j).core.m_HookState == HOOK_IDLE)
						{
							add(p, {u.m_TargetX, u.m_TargetY, u.m_Direction, u.m_Jump, 1});
							break;
						}
					}
					vec2 delta = c.velocity(t + 3) - vel + (c.pos(t) - pos) * .085f - vec2(0, float(tu.m_Gravity) * 3.f);
					if(delta.y > 0)
						delta.y /= .3f;
					if(length(delta) > .01f)
					{
						Ray toward = Fan::aim(delta);
						aim(toward, d);
						if(steer != d)
							aim(toward, steer);
						for(float side : {-.19f, .19f})
							aim(Fan::aim(Fan::turn(toward.dir, side)), d);
					}
					// Solve for a nearly tangential pull at contact. This only adds rays.
					float force = tu.m_HookDragAccel, limit = tu.m_HookDragSpeed;
					if(length(vel) < limit - force - 1 || force <= 0)
						return;
					vec2 v = vel, q = pos;
					for(int delay = 0; delay < 4; ++delay)
					{
						v.x = SaturatedAdd(-float(tu.m_AirControlSpeed), float(tu.m_AirControlSpeed), v.x, d * float(tu.m_AirControlAccel));
						v.y += float(tu.m_Gravity);
						float cap = std::max(limit, length(v)) - .026f;
						if(length(v) > .1f && length(v) + force > cap)
						{
							vec2 dir = normalize(v);
							for(float sign : {1.f, -1.f})
							{
								vec2 lo = dir, hi = -dir, h = vec2(-dir.y, dir.x) * sign;
								for(int k = 0; k < 11; ++k)
								{
									vec2 pull(h.x * (d * h.x > 0 ? .95f : .75f), h.y * (h.y > 0 ? .3f : 1.f));
									if(length(v + pull * force) > cap)
										lo = h;
									else
										hi = h;
									h = normalize(lo + hi);
								}
								vec2 pt;
								if(!hookTarget(q, hi, pt))
									continue;
								float flight = (distance(pt, pos) - 42.f) / std::max(1.f, float(tu.m_HookFireSpeed));
								if(flight < delay - .05f || flight > delay + 1.05f)
									continue;
								Ray r = Fan::aim(pt - pos);
								add(p, {r.x, r.y, d, 0, 1});
							}
						}
						float ramp = VelocityRamp(length(v) * 50.f, tu.m_VelrampStart, tu.m_VelrampRange, tu.m_VelrampCurvature);
						q += vec2(round_to_int(v.x * ramp), round_to_int(v.y));
					}
				}
				void adjust(const State &p, size_t begin)
				{
					const int t = p.hint;
					if(t >= c.finish)
						return;
					const bool idle = p.s.core.m_HookState == HOOK_IDLE;
					const bool aimMatters = idle || (c.f.hookPortals && p.s.core.m_HookState == HOOK_FLYING);
					auto offer = [&](int x, int y, const Input &u) {
						for(size_t i = begin; i < jobs.size(); ++i)
						{
							auto &a = jobs[i].input;
							if(a.m_Direction == u.m_Direction && a.m_Jump == u.m_Jump && a.m_Hook == u.m_Hook &&
								(!u.m_Hook || !aimMatters || (a.m_TargetX == x && a.m_TargetY == y)))
								return;
						}
						add(p, {x, y, u.m_Direction, u.m_Jump, u.m_Hook});
					};
					const auto &ref = c.ref.inputs[t];
					offer(ref.m_TargetX, ref.m_TargetY, ref);
					if(!idle)
						return;
					for(int dt : {0, -1, 1, -2, 2})
					{
						int i = t + dt;
						if(i < 0 || i >= c.finish || c.at(i).core.m_HookState != HOOK_IDLE)
							continue;
						const auto &u = c.ref.inputs[i];
						if(!u.m_Hook)
							continue;
						int end = i + 1;
						bool transferred = false;
						while(end < c.finish && c.at(end).core.m_HookState == HOOK_FLYING)
						{
							transferred |= c.at(end).teleHook;
							++end;
						}
						if(c.at(end).core.m_HookState != HOOK_GRABBED)
							continue;
						// The remote anchor is not the direction to the entrance.
						if(transferred)
						{
							offer(u.m_TargetX, u.m_TargetY, u);
							break;
						}
						auto dir = c.at(end).exactHookPos - p.s.pos();
						if(length(dir) < 12.f)
							continue;
						auto ray = Fan::aim(dir);
						float shift = std::clamp(9.f / length(dir), .003f, .12f) / std::clamp(pass, 1, FineAimPass);
						for(const auto &r : {ray, Fan::aim(Fan::turn(ray.dir, shift)), Fan::aim(Fan::turn(ray.dir, -shift))})
							offer(r.x, r.y, u);
						if(variation == Variation::Flight || variation == Variation::Combined)
						{
							// Decide again after launch, before the hook reaches the wall.
							for(int direction : {-1, 0, 1})
							{
								add(p, {ray.x, ray.y, direction, 0, 1});
								jobs.back().splitFlight = true;
							}
							if(p.s.spareJump())
								add(p, {ray.x, ray.y, u.m_Direction, 1, 1});
						}
						break;
					}
				}
				void dash(const State &p, int fire)
				{
					const vec2 wish = c.pos(p.hint + 12) - p.s.pos();
					const auto forward = Fan::aim(length(wish) > 1.f ? wish : stations[p.hint].f);
					auto offer = [&](const Ray &ray) {
						const int drive = (ray.x > 0) - (ray.x < 0);
						add(p, {ray.x, ray.y, drive}, fire);
						if(p.s.core.m_HookState == HOOK_GRABBED)
							add(p, {ray.x, ray.y, drive, 0, 1}, fire);
					};
					offer(forward);
					for(float sine : {-.22f, .22f})
						offer(Fan::aim(Fan::turn(forward.dir, sine)));
					for(int i = int((int64_t(p.id) + 1 + pass) % FanPhases); i < int(fan.size()); i += FanPhases)
						if(dot(forward.dir, fan[i].dir) > 0.f)
							offer(fan[i]);
				}

				// A dry reference may skirt a freeze corner. Let neighbouring
				// branches try cutting it even if the reference never freezes.
				bool nearIce(const State &p) const
				{
					if(p.s.onIce)
						return true;
					const auto &tu = local(*p.world)->Core()->m_Tuning;
					const vec2 v = p.s.vel();
					const float ramp = VelocityRamp(length(v) * 50.f, tu.m_VelrampStart, tu.m_VelrampRange, tu.m_VelrampCurvature);
					for(int t = 1; t <= 5; ++t)
					{
						const vec2 drift(v.x * ramp * t, v.y * t + float(tu.m_Gravity) * t * (t + 1) * .5f);
						if(c.f.frozen[c.f.cell(p.s.pos() + drift)])
							return true;
					}
					return false;
				}

				// Ordinary actions only: the world owns all bounces and hits.
				void rifle(const State &p, int fire)
				{
					const auto &tu = local(*p.world)->Core()->m_Tuning;
					if(tu.m_LaserBounceNum < 1 || p.world->m_WorldConfig.m_OldLaser || !p.world->m_WorldConfig.m_IsDDRace)
						return;
					const vec2 pos = p.s.pos(), velocity = p.s.vel();
					const float delay = std::floor(p.world->GameTickSpeed() * float(tu.m_LaserBounceDelay) / 1000.f);
					if(delay < 1.f || delay > p.world->GameTickSpeed())
						return;
					const float ramp = VelocityRamp(length(velocity) * 50.f, tu.m_VelrampStart, tu.m_VelrampRange, tu.m_VelrampCurvature);
					const vec2 travel(velocity.x * ramp, velocity.y);
					auto ahead = [&](float t) { return pos + travel * t + vec2(0, float(tu.m_Gravity) * t * (t + 1.f) * .5f); };
					if(!p.s.onIce && !c.f.frozen[c.f.cell(ahead(1))] && !c.f.frozen[c.f.cell(ahead(2))] && !c.f.frozen[c.f.cell(ahead(3))])
						return;
					const int drive = (velocity.x > 0) - (velocity.x < 0);
					const auto &ray = fan[(int64_t(p.id) + 1 + pass) % fan.size()];
					add(p, {ray.x, ray.y, drive}, fire);
					Ray reflected;
					if(Fan::reflect(c.f.map, pos, ahead(delay), vec2(0, 0), tu.m_LaserReach, reflected))
						add(p, {reflected.x, reflected.y, drive}, fire);
					// A thick wall of freeze may need a second bounce. Spread the
					// fan only on an actual crossing attempt, not on the whole map.
					if(c.bypass >= 0 && tu.m_LaserBounceNum >= 2 && c.f.frozen[c.f.cell(ahead(delay))])
					{
						for(int offset : {9, 18, 27})
						{
							const auto &other = fan[(int64_t(p.id) + 1 + pass + offset) % fan.size()];
							add(p, {other.x, other.y, drive}, fire);
						}
					}
				}

				void actions(const State &p)
				{
					if(p.s.immobilized() && !local(*p.world)->m_CanMoveInFreeze)
					{
						add(p, {});
						return;
					}
					const size_t begin = jobs.size();
					propose(p);
					if(p.s.core.m_HookState == HOOK_IDLE && support(p.s))
					{
						const size_t end = jobs.size();
						for(size_t i = begin; i < end; ++i)
						{
							auto u = jobs[i].input;
							if(u.m_Hook && !u.m_Jump)
								add(p, {u.m_TargetX, u.m_TargetY, u.m_Direction, 1, 1});
						}
					}
					if(pass)
						adjust(p, begin);
					if(!weapons)
						return;
					const Load gun = Load::read(*p.world);
					if(gun.active == WEAPON_NINJA)
					{
						if(gun.has(WEAPON_NINJA) && !gun.reload && !(gun.fire & 1) && !gun.dashTicks && !p.s.freeze)
							dash(p, (gun.fire + 1) & 63);
						return;
					}
					// HandleJetpack applies thrust every held tick, independently of
					// the reload timer. Holding does not advance the fire counter.
					const bool jet = p.s.jetpack && local(*p.world)->GetWeaponGot(WEAPON_GUN);
					const size_t movementEnd = jobs.size();
					if(jet && gun.active == WEAPON_GUN)
					{
						const vec2 wish = c.pos(p.hint + 6) - p.s.pos() - p.s.vel() * 3.f;
						const auto thrust = Fan::aim(-wish);
						const int move = wish.x > 0 ? 1 : -1;
						for(const auto &ray : {thrust, Fan::aim(Fan::turn(thrust.dir, .6f)), Fan::aim(Fan::turn(thrust.dir, -.6f)), Fan::aim(vec2(0, 1))})
							for(int h = 0; h <= int(p.s.core.m_HookState > HOOK_IDLE); ++h)
								add(p, {ray.x, ray.y, move, 0, h}, gun.fire | 1);
					}
					if(gun.reload || (gun.fire & 1) || gun.since >= 0 || gun.bounce >= 0)
						return;
					if(jet && gun.active != WEAPON_GUN)
					{
						for(size_t i = begin; i < movementEnd && i < begin + 3; ++i)
						{
							Proposal select = jobs[i];
							select.input.m_WantedWeapon = WEAPON_GUN + 1;
							jobs.push_back(select);
						}
					}
					if(!gun.owned)
						return;
					// HandleWeaponSwitch reads both the direct and the previous predicted
					// input. Keep asking until the world actually selects the weapon.
					const bool crossing = pass && gun.has(WEAPON_LASER) && (c.at(p.hint + 4).freeze || nearIce(p));
					const bool canBeam = gun.has(WEAPON_LASER) && (c.frontier || crossing);
					const bool useBeam = canBeam && (p.s.onIce || p.hint + 16 >= c.finish || crossing);
					int weapon = WEAPON_LASER;
					if(!useBeam && gun.has(WEAPON_GRENADE))
						weapon = WEAPON_GRENADE;
					else if(!useBeam && gun.has(WEAPON_SHOTGUN))
						weapon = WEAPON_SHOTGUN;
					if(weapon == WEAPON_LASER && !canBeam)
						return;
					if(!useBeam && gun.dualBoost(run))
					{
						// Preserve an uninterrupted shotgun history for a return beam,
						// but let basic steering branches switch to the other booster.
						const int requested = gun.wanted - 1;
						if((requested == WEAPON_SHOTGUN || requested == WEAPON_GRENADE) && requested != gun.active)
							weapon = requested;
						else
						{
							if(gun.active == WEAPON_SHOTGUN)
								weapon = WEAPON_SHOTGUN;
							const int other = weapon == WEAPON_GRENADE ? WEAPON_SHOTGUN : WEAPON_GRENADE;
							for(size_t i = begin; i < movementEnd && i < begin + 3; ++i)
							{
								Proposal select = jobs[i];
								select.input.m_WantedWeapon = other + 1;
								jobs.push_back(select);
							}
						}
					}
					if(gun.active != weapon)
					{
						for(size_t i = begin; i < movementEnd; ++i)
							jobs[i].input.m_WantedWeapon = weapon + 1;
						return;
					}
					if(weapon == WEAPON_LASER)
					{
						rifle(p, (gun.fire + 1) & 63);
						return;
					}
					// A newly acquired grenade can brake the incoming motion in a
					// pocket. The pickup is an intermediate goal, not the finish.
					const bool leaving = c.pickup == weapon;
					if(weapon != WEAPON_GRENADE || (!leaving && p.hint + 7 >= c.finish))
						return;
					vec2 wish = c.pos(leaving ? c.finish - 8 : p.hint + 8) - p.s.pos();
					if(length(wish) < 1)
						return;
					const int fire = (gun.fire + 1) & 63;
					const int drive = wish.x >= 0 ? 1 : -1;
					const auto &tu = local(*p.world)->Core()->m_Tuning;
					const int hold = p.s.core.m_HookState == HOOK_GRABBED || p.s.core.m_HookState == HOOK_FLYING;
					for(const Ray &r : Burst::grenadeAims(c.f.map, fan, p.s, normalize(wish), tu, p.world->GameTickSpeed()))
						for(int h = 0; h <= hold; ++h)
						{
							for(int d : {drive, 0, -drive})
								add(p, {r.x, r.y, d, 0, h}, fire);
							if(!(p.s.core.m_Jumped & 3) || support(p.s))
								add(p, {r.x, r.y, drive, 1, h}, fire);
						}
				}

				// A possible jump increases priority, never the simulated velocity.
				float charge(const Proposal &o, const CTuningParams &tu, bool grounded) const
				{
					const auto &s = o.end;
					float v = length(s.vel()), vx = s.vel().x, vy = s.vel().y;
					if(std::abs(vx) < 7.f || vy > 14.f || o.hint + 9 >= c.finish)
						return 0;
					const float g = tu.m_Gravity, j = tu.m_GroundJumpImpulse, air = tu.m_AirJumpImpulse;
					float dx = vx * VelocityRamp(v * 50.f, tu.m_VelrampStart, tu.m_VelrampRange, tu.m_VelrampCurvature);
					float power = std::sqrt(v * v + ((s.core.m_Jumped & 2) ? 0 : .45f * air * air));
					float bonus = .58f * (power - v);
					float energy = std::sqrt(vx * vx + j * j + .54f * air * air) - power;
					if(energy <= 0)
						return bonus;
					if(grounded)
						return bonus + .83f * energy;
					float best = 0;
					for(int n = 1; n <= 14; ++n)
					{
						float x = s.pos().x + dx * n - c.f.grid.m_Origin.x;
						if(x < 16 || x >= c.f.w * 32 - 16)
							break;
						float y = s.pos().y + n * vy + .5f * g * n * (n + 1) - c.f.grid.m_Origin.y;
						float sink = vy + g * n;
						if(sink < -3 || sink > 14)
							continue;
						for(const auto &floor : (*floors)[int(x) / 32])
						{
							float err = std::abs(y - (floor.row * 32.f - 17.f));
							if(err > 14 + n * 3)
								continue;
							float worth = (1.f - n / 18.f) * std::max(0.f, 1.f - err / (16.f + n * 3)) * floor.clearance;
							best = std::max(best, worth * std::clamp((14.f - sink) / 7.f, .1f, 1.f));
						}
					}
					return bonus + .76f * best * energy;
				}
				float intercept(const Proposal &o, const CTuningParams &tu) const
				{
					const auto v = o.end.vel(), x = o.end.pos();
					const float g = tu.m_Gravity, speed = length(v);
					float vx = v.x * VelocityRamp(speed * 50.f, tu.m_VelrampStart, tu.m_VelrampRange, tu.m_VelrampCurvature);
					if(std::abs(vx) < 9 || dot(stations[o.hint].f, v) < 5 || v.y > 19)
						return INF;
					float best = INF;
					for(const auto &pad : targets[o.hint])
					{
						float y = pad.y - x.y;
						int t0 = std::max(1, int(std::ceil(((vx > 0 ? pad.x0 : pad.x1) - x.x) / vx)));
						int t1 = std::min(31, int(std::floor(((vx > 0 ? pad.x1 : pad.x0) - x.x) / vx)));
						if(t0 > t1 || y < -86 || y > 280)
							continue;
						for(int j = t0; j <= t1; ++j)
						{
							float need = y / j - g * (j + 1) * .5f;
							float incoming = need + j * g;
							if(incoming < -2 || incoming > 16 || std::abs(need - v.y) > std::min(6.f, j * .72f))
								continue;
							float power = std::sqrt(std::max(0.f, speed * speed + 2 * g * y - incoming * incoming));
							float err = .40f * std::abs(need - v.y) + .10f * std::max(0.f, incoming - (std::abs(vx) > 16.f ? 7.f : 5.f));
							best = std::min(best, .095f * j + err - .41f * (power - 15));
						}
					}
					return best;
				}
				void seed(Layer &layer, int tick) const
				{
					auto &v = layer.pending;
					if(c.climb || retry || int(v.size()) <= width)
						return;
					std::vector<std::pair<float, int>> order;
					for(int i = 0; i < int(v.size()); ++i)
					{
						const auto &o = v[i];
						const auto &s = o.end;
						if(std::abs(s.vel().x) < 9 || o.hint + 9 >= c.finish || targets[o.hint].empty())
							continue;
						const auto &station = stations[o.hint];
						float lag = tick - (station.arc + dot(s.pos() - station.x, station.f)) / 15.f;
						if(o.score > lag - 3.f)
							continue;
						float merit = -.45f * (std::abs(s.vel().x) - 15.f);
						if(!support(s))
						{
							if(o.input.m_Jump && support(o.parent->s))
								merit -= .7f;
							else
								merit = intercept(o, local(*o.parent->world)->Core()->m_Tuning);
						}
						if(merit < INF / 2)
							order.emplace_back(.44f * lag + .18f * o.score + merit, i);
					}
					std::sort(order.begin(), order.end());
					std::unordered_map<Key, int, Hash> bins;
					for(auto [score, i] : order)
					{
						auto &s = v[i].end.core;
						Key bin{{s.m_X / 42, s.m_Y / 25, s.m_VelY / 550, s.m_Jumped & 2, s.m_HookState}};
						if(!bins.emplace(bin, i).second)
							continue;
						v[i].score -= 10000.f;
						if(int(bins.size()) >= width / 8)
							break;
					}
				}
				float match(const Trace &s, int t, int tick) const
				{
					vec2 forward = c.pos(t + 1) - c.pos(t - 1);
					float part = std::clamp(2.f * dot(s.pos() - c.pos(t), forward) / std::max(1.f, dot(forward, forward)), -.9f, .9f);
					const auto &a = c.at(t);
					const auto &b = c.at(t + (part < 0 ? -1 : 1));
					vec2 d = s.pos() - mix(a.pos(), b.pos(), std::abs(part));
					vec2 dv = s.vel() - mix(a.vel(), b.vel(), std::abs(part));
					float err = length(d) + 1.8f * length(dv) + length(d + dv * 4.f);
					if((s.core.m_Jumped ^ a.core.m_Jumped) & 2)
						err += 4.f;
					if(a.core.m_HookState > HOOK_IDLE && c.at(t + 1).core.m_HookState > HOOK_IDLE)
						err += s.core.m_HookState != a.core.m_HookState ? 8.f : std::min(8.f, distance(s.exactHookPos, a.exactHookPos) * .08f);
					return err - 5.f * (t + part - tick);
				}
				void rank(Proposal &o, int tick, const CTuningParams &tu, bool grounded) const
				{
					const vec2 x = o.end.pos(), v = o.end.vel();
					int base = o.parent->thaw.hint >= 0 && !o.end.freeze ? o.parent->thaw.hint : o.parent->hint;
					int t = base;
					float best = INF;
					for(int i = std::max(0, base - 6); i <= std::min(c.finish, base + 22); ++i)
					{
						vec2 delta = x - stations[i].x;
						float e = dot(delta, delta);
						if(e < best)
						{
							t = i;
							best = e;
						}
					}
					o.hint = t;
					const auto &mark = stations[t];
					const vec2 rel = x - mark.x;
					o.side = dot(rel, mark.side);
					if(c.climb)
					{
						const auto m = c.launch->uphill(x);
						o.guard = m.distance - 5.f * dot(v, m.flow) + .6f * std::abs(o.side);
						o.score = m.distance - 8.f * dot(v, m.flow) + 2.f * v.y + ((o.end.core.m_Jumped & 2) ? 30.f : 0.f);
						return;
					}
					const float speed = length(v);
					float ramp = VelocityRamp(speed * 50.f, tu.m_VelrampStart, tu.m_VelrampRange, tu.m_VelrampCurvature);
					const vec2 motion(v.x * ramp, v.y);
					float stride = std::max(11.f, length(motion));
					float progress = mark.arc + dot(rel, mark.f), lag = tick - progress / 15.f;
					float g = tu.m_Gravity, danger = 0, bend = 0, alignment = 0, opportunity = 0;
					// When a bend defeats the fast beam, measure the room to brake
					// up to the first loss of control, not the wall behind the ice.
					// Do not penalize a planned crossing or exclude native shortcuts.
					const bool protect = retry >= 2 && c.f.crossings;
					int idx = t;
					for(int n : {3, 6, 10, 15})
					{
						while(idx < c.finish && stations[idx].arc < progress + stride * n)
							++idx;
						const auto &p = stations[idx];
						float dt = std::clamp((p.arc - progress) / stride, 1.f, float(n + 1));
						float cosine = dot(mark.f, p.f);
						float weight = n <= 6 ? 1.f : (n <= 10 ? .65f : .4f);
						bend = std::max(bend, (1.f - cosine) * weight);
						vec2 ballistic = x + motion * dt + vec2(0, g * dt * (dt + 1) * .5f);
						float lateral = dot(p.side, ballistic - p.x);
						const bool dry = protect && idx < mark.dryUntil;
						float lo = dry ? p.dryLo : p.lo, hi = dry ? p.dryHi : p.hi;
						float margin = std::min(10.f, .1f * (hi - lo));
						float miss = lateral - std::clamp(lateral, lo + margin, hi - margin);
						// Compare saving the impulse for different future ticks. Jump
						// resets vertical speed, so using it during a fall is worth more
						// than during a climb. This is an ordering estimate only.
						if(o.end.spareJump() && !grounded && n >= 6 && cosine > -.2f)
						{
							const float rise = std::max(miss * p.side.y, (ballistic.y - p.x.y) * std::max(0.f, -p.f.y));
							if(rise > 0)
							{
								for(float wait : {1.f, dt * .5f, dt * .75f})
								{
									const float lift = (dt - wait) * (v.y + g * (wait + 1.f) + float(tu.m_AirJumpImpulse));
									opportunity = std::max(opportunity, (rise - std::abs(rise - lift)) / stride);
								}
							}
						}
						float accel = std::abs(p.side.x) * 2.8f + std::abs(p.side.y) * (miss * p.side.y < 0 ? .75f : 2.55f);
						if(cosine > .18f && idx < c.finish)
							danger += std::max(0.f, std::abs(miss) - .32f * accel * dt * (dt - 1.f)) * (.36f / dt);
						if(n == 10)
							alignment = dot((p.x - x) / dt, motion) / stride;
					}
					float power = std::sqrt(std::max(0.f, speed * speed - 2 * g * rel.y));
					float guide = lag - .23f * dot(motion, mark.f) - .19f * alignment - .38f * power + .56f * danger;
					guide += std::clamp(bend, 0.f, 1.f) * (.50f * std::max(0.f, speed - 17.f) + .07f * std::abs(dot(motion, mark.side)));
					o.score = mix(lag, guide, std::clamp((stations.back().arc - progress) / 200.f, 0.f, 1.f)) - charge(o, tu, grounded);
					o.score -= std::min(4.f, opportunity);
					if(o.gun.since >= 0)
						o.score -= .8f;
					if(pass)
					{
						o.guard = match(o.end, t, tick);
						if(variation == Variation::Pace || variation == Variation::Combined)
						{
							const int lo = std::max(0, t - 5), hi = std::min(c.finish, t + 5);
							const float pace = std::max(4.f, (stations[hi].arc - stations[lo].arc) / std::max(1, hi - lo));
							o.score += progress / 15.f - t - dot(rel, mark.f) / pace;
						}
						if(o.end.start >= 0 && c.at(t).start >= 0)
							o.score += std::clamp(float(c.at(t).start - o.end.start), -12.f, 12.f);
						return;
					}
					// Keep a slower, steerable family through bends even when the
					// velocity leaders are about to run out of stopping distance.
					vec2 carrot = c.pos(t + 5) - x;
					vec2 goal = carrot / std::max(5.f, length(carrot) / (retry ? 11.f : 15.f));
					o.guard = .55f * lag + .024f * length(rel) + .50f * length(motion - goal) + .45f * danger;
					if(retry)
					{
						// The closest cross-section can belong to the other side of a
						// hairpin. Retain a family ranked by walk distance and whether
						// its momentum leaves room to steer before a blocked tile.
						float risk = 0;
						for(int n = 1; n <= 10; ++n)
						{
							vec2 p = x + motion * float(n) + vec2(0, g * n * (n + 1) * .5f);
							const int k = c.f.cell(p);
							if(!c.f.open[k] || (protect && c.f.frozen[k] && (mark.dryUntil > c.finish || progress + stride * n < stations[mark.dryUntil].arc)))
							{
								risk = (11 - n) * (11 - n) * .16f;
								break;
							}
						}
						o.score = mix(o.score, o.guard, retry == 1 ? .67f : .90f) + .6f * risk;
						int k = c.f.cell(x);
						float remaining = c.cost[k] + distance(x, c.f.center(k));
						o.guard = remaining / 12.f + .27f * length(motion - goal) + risk;
					}
					if(!c.frontier && t + 9 >= c.finish)
					{
						float closing = distance(c.pos(c.finish), x) / 15.f;
						o.guard = o.score = tick - stations.back().arc / 15.f + closing;
					}
					if(c.launch && o.end.start < 0)
					{
						const auto &g0 = *c.launch;
						const float dx = (x.x - g0.drop.x) * g0.sign, dy = g0.drop.y - x.y, vx = v.x * g0.sign;
						if(dx < 260.f && dy > 120.f)
						{
							float room = dy - std::max(0.f, v.y) * std::max(0.f, v.y) / 3.4f;
							float swing = std::clamp((280.f - room) / 230.f, 0.f, 1.f);
							const float drift = (1.f - swing) * (1.8f * std::abs(dx + 4 * vx) - 7 * v.y);
							o.score = lag + (-15.f * speed + drift - swing * (12.f * vx + .35f * dx) + std::max(0.f, -room) * 2.f) / 15.f;
						}
						else
							o.score -= .75f * vx - .018f * std::abs(dy - 5 * v.y);
					}
				}

				// A reflected shot is proposed on the tick when the tee could receive
				// it. Fork a retained ancestor and re-simulate the shot and its flight.
				// No ancestor exists before the protected prefix (or a recovery cut).
				void shotgun(int tick, const State &p, std::vector<State> &shots)
				{
					const auto *tee = local(*p.world);
					if(tee->GetActiveWeapon() != WEAPON_SHOTGUN || tee->GetReloadTimer() || p.hint + 3 >= c.finish)
						return;
					const auto &tu = tee->Core()->m_Tuning;
					const int wait = int(p.world->GameTickSpeed() * float(tu.m_LaserBounceDelay) / 1000.f);
					if(wait < 2 || wait > 16 || tick < wait)
						return;
					int elapsed = 0, id = p.id, n = 0;
					std::array<int, 16> edges;
					while(id >= 0 && elapsed < wait)
					{
						edges[n++] = id;
						elapsed += history[id].count;
						id = history[id].prev;
					}
					if(id < 0 || elapsed >= int(calendar.size()) || tick < elapsed)
						return;
					const auto &past = calendar[(tick - elapsed) % calendar.size()].beam;
					int slot = history[id].slot;
					if(slot < 0 || slot >= int(past.size()) || past[slot].id != id)
						return;
					const State &base = past[slot];
					auto w = copy(*base.world);
					Trace s = base.s;
					if(run.failed)
						return;
					const int saved = int(history.size());
					const size_t savedSamples = samples.size();
					auto attempt = [&]() {
						for(int i = n - 1; i >= 0; --i)
						{
							const Edge edge = history[edges[i]];
							if(edge.input.m_Fire >= 0 && (edge.input.m_Fire & 1))
								return false;
							for(int j = 0; j < edge.count; ++j, --elapsed)
							{
								Input u = edge.input;
								if(elapsed == wait)
								{
									const Load gun = Load::read(*w);
									vec2 wish = c.pos(p.hint + 8) - p.s.pos();
									Ray aim;
									if(gun.active != WEAPON_SHOTGUN || gun.reload || (gun.fire & 1) || gun.bounce >= 0 ||
										(u.m_Hook && s.core.m_HookState == HOOK_IDLE) || length(wish) < 1 ||
										!Fan::reflect(c.f.map, s.pos(), p.s.pos(), normalize(wish), tu.m_LaserReach, aim))
										return false;
									u.m_TargetX = aim.x;
									u.m_TargetY = aim.y;
									u.m_Fire = (gun.fire + 1) & 63;
								}
								else if(elapsed < wait)
									u.m_Fire = -1;
								const int hook = s.core.m_HookState;
								if(!run.step(*w, u) || !c.f.capture(*w, s) || s.finish >= 0 || s.pending)
									return false;
								history.push_back({id, 1, u, -1, samples.size()});
								if(drawing)
									samples.push_back(Sample::read(s, hook));
								id = int(history.size()) - 1;
							}
						}
						const auto gun = Load::read(*w);
						return gun.bounce == w->GameTick() - wait && gun.attack == gun.bounce && s.pos() == p.s.pos() && s.vel() == p.s.vel();
					};
					if(!attempt())
					{
						history.resize(saved);
						samples.resize(savedSamples);
						spare.push_back(std::move(w));
						return;
					}
					shots.push_back({id, p.hint, s, std::move(w)});
				}

				// Simulate loss of control all the way to a real thaw. The parent
				// can still choose its last jump, hook and velocity on the entry tick.
				// No snapshot, timer or position is edited to manufacture the exit.
				void cross(int tick)
				{
					const auto &origin = c.ref.path.back();
					const int source = origin.immobilized() || origin.pending || origin.onIce ? INT_MAX : c.f.level(c.f.cell(origin.pos()));
					std::vector<Proposal> arrivals;
					for(const auto &o : jobs)
					{
						if(!o.count || !o.end.immobilized() || o.end.finish >= 0)
							continue;
						if(!o.parent->s.immobilized() && !o.parent->s.pending && c.frontier && o.parent->hint + 24 < c.finish)
							continue;
						arrivals.push_back(o);
					}
					if(arrivals.empty())
						return;
					run.parallel(int(arrivals.size()), [&](int i, int lane) {
						auto &o = arrivals[i];
						o.score = INF;
						auto &w = *run.scratch[lane];
						if(!run.restore(w, *o.parent->world))
							return;
						Trace s = o.parent->s;
						for(int k = 0; k < o.count; ++k)
							if(!run.step(w, o.input) || !c.f.capture(w, s))
								return;
						const int limit = 2 * std::max(std::min(s.freeze, 30 * w.GameTickSpeed()), w.PredictionConfig().m_SvFreezeDelay * w.GameTickSpeed()) + w.GameTickSpeed();
						const Input idle = Control{}.input();
						while((s.immobilized() || s.pending) && s.finish < 0)
						{
							if(o.coast >= limit || (o.coast % 16 == 0 && !run.active()))
								return;
							if(o.coast >= 8 && !s.pending && (s.onIce || s.deep) && s.vel() == vec2(0, 0) && s.prev == s.pos() && !w.FindFirst(World::ENTTYPE_PROJECTILE))
								return;
							if(!run.step(w, idle) || !c.f.capture(w, s))
								return;
							++o.coast;
						}
						const int k = c.f.cell(s.pos());
						// Never promote an estimated landing. An entry must actually
						// restore control on a reachable bank, or hit the real goal.
						if(s.finish < 0)
						{
							if(s.onIce || s.live || s.immobilized() || !c.f.open[k])
								return;
							if(c.bypass >= 0)
							{
								// Same-bank shortcuts must regain control at the proposed
								// exit, not simply wait out the timer on the entrance side.
								if(c.f.level(k) != source || distance(s.pos(), c.f.center(c.bypass)) > 64.f ||
									o.coast >= w.PredictionConfig().m_SvFreezeDelay * w.GameTickSpeed() - 1)
									return;
							}
							else if(c.f.level(k) >= source)
								return;
						}
						o.end = s;
						if(weapons)
							o.gun = Load::read(w);
						o.score = float(tick) + o.count + o.coast;
					});
					for(const auto &o : arrivals)
					{
						if(o.score >= INF)
							continue;
						if(crossingScore < INF && ((o.end.finish >= 0) == (crossing.end.finish >= 0) ? o.score >= crossingScore : o.end.finish < 0))
							continue;
						crossingParent = o.parent->id;
						crossing = o;
						crossing.parent = nullptr;
						crossingScore = o.score;
						closeAt = std::min(closeAt, tick + (o.end.finish >= 0 ? 0 : 16));
					}
				}

				// During refinement a frozen tee cannot steer toward the reference
				// arc. Compare the actual time, position and velocity when it regains
				// control instead. The forecast never replaces a simulated state.
				void rankThaw(Proposal &o, int tick, World &w) const
				{
					if(!o.end.freeze || o.end.pending || o.end.finish >= 0 || local(w)->m_CanMoveInFreeze)
						return;
					if(o.parent->thaw.hint >= 0)
						o.thaw = o.parent->thaw;
					else if(!o.parent->s.freeze)
					{
						int exit = o.hint;
						while(exit < c.finish && exit < o.hint + 24 && !c.at(exit).freeze)
							++exit;
						if(!c.at(exit).freeze)
							return;
						while(exit < c.finish && c.at(exit).freeze)
							++exit;
						Trace s = o.end;
						int time = tick;
						const Input idle = Control{}.input();
						const int limit = std::min(450, exit - o.hint + 24);
						while(s.freeze)
						{
							if(time - tick >= limit || (time % 16 == 0 && !run.active()) ||
								!run.step(w, idle) || !c.f.capture(w, s) || s.pending || s.finish >= 0)
								return;
							++time;
						}
						if(s.onIce || s.live || distance(s.pos(), c.pos(exit)) > 320.f)
							return;
						const auto &gate = stations[exit];
						const float lead = s.start >= 0 && c.at(exit).start >= 0 ? float(s.start - c.at(exit).start) : 0.f;
						const float pace = time - lead - (gate.arc + dot(s.pos() - gate.x, gate.f)) / 15.f;
						o.thaw = {exit, pace - .36f * dot(s.vel(), gate.f) - .21f * length(s.vel()), match(s, exit, time) - 5.f * lead};
					}
					if(o.thaw.hint < 0)
						return;
					o.score = o.thaw.score;
					o.guard = o.thaw.guard;
				}

				void grow(int tick, Layer &layer)
				{
					const auto &beam = layer.beam;
					jobs.clear();
					for(const auto &p : beam)
					{
						actions(p);
						if(weapons && !p.s.freeze && layer.shots.size() < size_t(width / 4))
							shotgun(tick, p, layer.shots);
					}
					for(const auto &p : layer.shots)
						for(int d : {-1, 0, 1})
						{
							add(p, {0, -1000, d, 0, 0});
							if(p.s.core.m_HookState > HOOK_IDLE)
								add(p, {0, -1000, d, 0, 1});
						}
					run.parallel(int(jobs.size()), [&](int i, int lane) {
						auto &o = jobs[i];
						World &w = *run.scratch[lane];
						if(!run.restore(w, *o.parent->world))
							return;
						Trace s = o.parent->s;
						for(int n = 1; n <= Reach; ++n)
						{
							if(!run.step(w, o.input) || !c.f.capture(w, s) || (c.climb && (s.start >= 0 || s.onIce || s.immobilized())))
								return;
							bool contact = support(s);
							if(weapons)
							{
								o.gun = Load::read(w);
								const bool thrust = o.parent->s.jetpack && o.gun.active == WEAPON_GUN && local(*o.parent->world)->GetReloadTimer();
								if((o.input.m_Fire >= 0 && !thrust && o.gun.attack != w.GameTick() - 1) ||
									(s.finish >= 0 && (o.gun.since >= 0 || (o.gun.fire & 1))))
									return;
							}
							// Inventory, portal and weapon transitions are decision points.
							const bool pickup = c.pickup >= 0 && o.gun.has(c.pickup);
							const bool event = c.upgraded(s) || s.pending || o.parent->s.pending || s.onIce || s.immobilized() || o.input.m_WantedWeapon || pickup || retry >= 2;
							if(!event && !o.splitFlight && s.finish < 0 && s.core.m_HookState == HOOK_FLYING && !contact && o.input.m_Fire < 0 && n < Reach)
								continue;
							if(!event && s.finish < 0 && o.input.m_Hook && s.core.m_HookState != HOOK_GRABBED && s.core.m_HookState != HOOK_FLYING)
								return;
							o.end = s;
							o.count = n;
							rank(o, tick + n, local(w)->Core()->m_Tuning, contact);
							if(!c.approach && c.via >= 0 && !pickup && o.hint > c.via + 3 && s.finish < 0)
								o.count = 0;
							if(pass && c.f.crossings && s.freeze)
								rankThaw(o, tick + n, w);
							break;
						}
					});
					run.account(int(beam.size() + layer.shots.size()), int(jobs.size()));
					for(const auto &o : jobs)
					{
						if(!o.count)
							continue;
						if(!pass && o.end.immobilized() && o.end.finish < 0 && !c.climb)
							continue; // resolved below as a single forced flight
						if(pass && o.end.finish >= 0)
						{
							// A faster arrival from spawn can be a slower race. Conversely a
							// longer preparation must not be cut at the old absolute finish.
							const auto &prior = c.ref.path.back();
							if(o.end.start < 0 || o.end.raceFinish != o.end.finish || o.end.finish - o.end.start >= prior.finish - prior.start)
								continue;
						}
						else if(pass && (o.hint < tick + o.count - 60 || std::abs(o.side) >= 340.f))
							continue;
						calendar[(tick + o.count) % calendar.size()].pending.push_back(o);
					}
					if((c.f.crossings || c.bypass >= 0) && !pass && !c.climb && (c.frontier || c.ref.path.back().immobilized() || c.ref.path.back().pending || c.ref.path.back().onIce))
						cross(tick);
					auto &next = calendar[(tick + 1) % calendar.size()];
					seed(next, tick + 1);
					if(!pass || tick + 1 >= c.finish)
						return;
					// The first guard is a real child, not a transplanted snapshot.
					const auto &parent = beam.front();
					auto &w = *run.scratch[0];
					Trace s = parent.s;
					const auto &u = c.ref.inputs[tick];
					if(!Plan::same(s, c.at(tick)) || !run.restore(w, *parent.world) || !run.step(w, u) ||
						!c.f.capture(w, s) || !Plan::same(s, c.at(tick + 1)))
					{
						run.failed = true;
						return;
					}
					next.pending.push_back({&parent, u, 1, tick + 1, 0.f, -INF, 0.f, s, weapons ? Load::read(w) : Load{}});
					run.account(0, 1);
				}
				void admit(Layer &layer)
				{
					auto &v = layer.pending;
					std::vector<int> order, best, overflow;
					order.reserve(v.size());
					for(int i = 0; i < int(v.size()); ++i)
						order.push_back(i);
					std::unordered_map<Key, int, Hash> seen, coarse;
					std::unordered_map<TrialKey, int, KeyHash> armed;
					// At each arrival tick let both strategies play on in native
					// worlds. Reserve unspent jumps until used, and stagger new
					// takeoffs so an earlier jump cannot crowd out all later ones
					// before they reach the exit. Unused slots remain competitive.
					std::array<int, 4> room{width / 5, width / 16, width / 16, width / 16};
					auto family = [](const Trace &s) {
						if(s.spareJump())
							return 0;
						return s.airAge >= 0 && s.airAge < 18 ? 1 + s.airAge / 6 : -1;
					};
					for(int k = 0; k < 2; ++k)
					{
						std::sort(order.begin(), order.end(), [&](int a, int b) {
							float x = k ? v[a].score : v[a].guard, y = k ? v[b].score : v[b].guard;
							return x == y ? a < b : x < y;
						});
						auto take = [&](int i) {
							const auto &o = v[i];
							const auto &s = o.end;
							Key q = key(s);
							q.v[0] = s.core.m_X / 3;
							q.v[1] = s.core.m_Y / 3;
							q.v[2] = s.core.m_VelX / 100;
							q.v[3] = s.core.m_VelY / 100;
							if(weapons ? !armed.emplace(TrialKey{q, o.gun}, i).second : !seen.emplace(q, i).second)
								return;
							Key bin{{o.hint / 2, round_to_int(o.side / 10.f), round_to_int(s.vel().x / 1.5f), round_to_int(s.vel().y / 1.5f), s.core.m_HookState}};
							const int slot = family(s);
							if(!c.climb)
								bin.v[8] = slot;
							if(weapons)
							{
								bin.v[5] = o.gun.since >= 0;
								bin.v[6] = (o.gun.reload + 5) / 6;
								bin.v[7] = o.gun.owned;
								bin.v[9] = o.gun.dashTicks;
								bin.v[10] = o.gun.active == WEAPON_LASER && o.gun.bounce >= 0;
								if(o.gun.dualBoost(run))
									bin.v[11] = o.gun.wanted ? o.gun.wanted : o.gun.active + 1;
							}
							if(++coarse[bin] > (k ? 3 : 1))
								overflow.push_back(i);
							else
							{
								best.push_back(i);
								if(slot >= 0)
									--room[slot];
							}
						};
						// A horizontal crossing may need momentum from a much earlier
						// swing. On the second approach keep fast native states alongside
						// the ordinary beam instead of braking every branch at the bank.
						if(!k && launchDir)
						{
							auto fast = order;
							std::stable_sort(fast.begin(), fast.end(), [&](int a, int b) {
								return launchDir * v[a].end.vel().x > launchDir * v[b].end.vel().x;
							});
							for(int i : fast)
							{
								if(v[i].end.onIce || launchDir * v[i].end.vel().x <= 0)
									continue;
								take(i);
								if(int(best.size()) >= width / 2)
									break;
							}
						}
						// A dash temporarily zeros core velocity and a returning
						// beam has not hit yet. Keep some of both until they resolve.
						if(k && weapons && !c.climb)
						{
							int available = width / 8;
							for(int i : order)
							{
								const auto &gun = v[i].gun;
								if(!gun.dashTicks && !(gun.active == WEAPON_LASER && gun.bounce >= 0))
									continue;
								const size_t before = best.size();
								take(i);
								if(best.size() > before && --available <= 0)
									break;
							}
						}
						if(k && !c.climb)
							for(int i : order)
							{
								const int slot = family(v[i].end);
								if(slot >= 0 && room[slot] > 0)
									take(i);
							}
						for(int i : order)
						{
							take(i);
							if(int(best.size()) >= (k ? width : width / 4))
								break;
						}
					}
					for(int i : overflow)
					{
						if(int(best.size()) >= width)
							break;
						best.push_back(i);
					}
					// Assign stable output slots before dispatch. Each replay writes only
					// to its own world; the coordinator appends history in selection order.
					layer.beam.resize(best.size());
					for(auto &p : layer.beam)
					{
						p.id = -1;
						p.world = acquire();
					}
					const int first = int(history.size());
					size_t sampleCount = samples.size();
					for(size_t i = 0; i < best.size(); ++i)
					{
						const auto &o = v[best[i]];
						history.push_back({o.parent->id, o.count, o.input, int(i), sampleCount});
						sampleCount += o.count;
					}
					if(drawing)
						samples.resize(sampleCount);
					run.parallel(int(best.size()), [&](int index, int) {
						const auto &o = v[best[index]];
						auto &child = layer.beam[index];
						auto &w = *child.world;
						if(!run.restore(w, *o.parent->world))
							return;
						child.s = o.parent->s;
						for(int k = 0; k < o.count; ++k)
						{
							const int hook = child.s.core.m_HookState;
							if(!run.step(w, o.input) || !c.f.capture(w, child.s))
								return;
							if(drawing)
								samples[history[first + index].sample + k] = Sample::read(child.s, hook);
						}
						if(!Plan::same(child.s, o.end) || (weapons && !(Load::read(w) == o.gun)))
							return;
						child.hint = o.hint;
						child.thaw = o.thaw;
						child.id = first + index;
					});
					for(size_t i = 0; i < best.size(); ++i)
					{
						if(layer.beam[i].id < 0)
						{
							run.failed = true;
							return;
						}
					}
					v.clear();
				}

				// The frontier can rewind or switch parents. Follow its actual edges,
				// never splice two unrelated frames or simulate a world for drawing.
				void draw(const Layer &layer, int begin, int tick)
				{
					const auto &ctx = run.context;
					const bool overlay = ctx.pOwner && ctx.InfoRunId;
					const bool branches = overlay && ctx.pOwner->m_aPfWantBranches[ctx.LivePrefix].load(std::memory_order_relaxed);
					const bool improving = overlay && run.service;
					if(!run.visual && !improving && !branches)
						return;

					const auto &beam = layer.beam;
					const State *lead = &beam.front();
					// On refinement slot zero is the protected reference, not a new attempt.
					if(pass && tick < c.finish)
					{
						for(const auto &p : beam)
							if(p.s.pos() != c.at(tick).pos())
							{
								lead = &p;
								break;
							}
					}

					Preview frame{};
					if(run.visual || improving)
					{
						PfChunkResult line;
						auto &path = improving ? frame.m_vAttempt : line.traj;
						path.reserve(size_t(begin) + tick + 1);
						auto append = [&](const Sample &s) {
							path.push_back(s.pos);
							if(!improving && s.pos != s.hook)
								line.hookSegs.push_back({s.pos, s.hook});
						};
						append({c.at(0).pos(), c.at(0).pos()});
						for(int i = 1; i <= begin; ++i)
							append(Sample::read(c.ref.path[i], c.ref.path[i - 1].core.m_HookState));
						std::vector<int> chain;
						for(int id = lead->id; id >= 0; id = history[id].prev)
							chain.push_back(id);
						for(auto it = chain.rbegin(); it != chain.rend(); ++it)
						{
							const auto &e = history[*it];
							for(int i = 0; i < e.count; ++i)
								append(samples[e.sample + i]);
						}
						if(!improving)
						{
							line.ticksSimulated = int(path.size()) - 1;
							run.visual(line, lead->s, c.f.estimate(lead->s).distance);
						}
					}
					if(branches)
					{
						for(const auto &p : beam)
						{
							if(frame.m_Tips == Preview::MAX_BRANCHES)
								break;
							if(&p == lead || !frame.TakeTip(p.s.pos()))
								continue;
							int remaining = Preview::TAIL_TICKS;
							for(int id = p.id; id >= 0 && remaining > 0; id = history[id].prev)
							{
								const auto &e = history[id];
								const auto &parent = e.prev >= 0 ? history[e.prev] : e;
								const vec2 start = e.prev >= 0 ? samples[parent.sample + parent.count - 1].pos : c.ref.path[begin].pos();
								for(int i = e.count - 1; i >= 0 && remaining > 0; --i, --remaining)
									frame.AddSegment(i ? samples[e.sample + i - 1].pos : start, samples[e.sample + i].pos);
							}
						}
					}
					if(overlay && (branches || improving))
						ctx.pOwner->PfPublishSearchPreview(ctx.LivePrefix, ctx.InfoRunId, std::move(frame));
				}

				Finished extract(const World &root, int begin, int id, const Trace &end, const Proposal *last = nullptr)
				{
					std::vector<int> chain;
					for(; id >= 0; id = history[id].prev)
						chain.push_back(id);
					Finished result;
					auto &plan = result.path;
					plan.phase = phase;
					plan.inputs.assign(c.ref.inputs.begin(), c.ref.inputs.begin() + begin);
					for(auto it = chain.rbegin(); it != chain.rend(); ++it)
					{
						const auto &e = history[*it];
						plan.inputs.insert(plan.inputs.end(), e.count, e.input);
					}
					if(last)
					{
						plan.inputs.insert(plan.inputs.end(), last->count, last->input);
						plan.inputs.insert(plan.inputs.end(), last->coast, Control{}.input());
					}
					auto w = copy(root);
					w->AdvanceMapPhase(phase);
					Trace s;
					if(run.failed || !c.f.capture(*w, s))
						return {};
					plan.path.reserve(plan.inputs.size() + 1);
					plan.path.push_back(s);
					for(const auto &input : plan.inputs)
					{
						if(run.obsolete() || (run.cancelled() && (pass || run.context.LivePrefix)) || s.finish >= 0 ||
							!run.step(*w, input) || !c.f.capture(*w, s))
							return {};
						plan.path.push_back(s);
						if(weapons)
							result.journal.push_back(Load::read(*w));
					}
					if(!Plan::same(s, end) || (last && weapons && !(Load::read(*w) == last->gun)))
						return {};
					spare.push_back(std::move(w));
					return result;
				}

				struct Checkpoint
				{
					int tick;
					float best;
					std::vector<State> beam;
				};
				std::deque<Checkpoint> backups;
				void recycle(std::vector<State> &states)
				{
					for(auto &s : states)
						spare.push_back(std::move(s.world));
					states.clear();
				}
				void save(const Layer &l, int tick, float best)
				{
					if(backups.size() >= 10)
					{
						recycle(backups.front().beam);
						backups.pop_front();
					}
					auto &saved = backups.emplace_back();
					saved.tick = tick;
					saved.best = best;
					for(size_t i = 0; i < l.beam.size(); i += std::max<size_t>(1, l.beam.size() / 16))
					{
						const auto &p = l.beam[i];
						saved.beam.push_back({p.id, p.hint, p.s, copy(*p.world)});
					}
				}

				// If progress slows, compare alternative jump dates at the SAME
				// arrival tick as the current beam. A late jump may require keeping
				// a hook for several ticks first. Do not prune those combinations on
				// their initial velocity. The saved worlds are all from this leg.
				void reconsider(int tick, float best, Layer &layer, std::vector<State> &parents)
				{
					if(backups.size() < 2 || tick % 12 || c.climb || pass || (c.launch && best == INF))
						return;
					const auto &recent = backups[backups.size() - 2];
					if(!retry && recent.best - best > (tick - recent.tick) * 10.f)
						return;
					struct Line
					{
						const State *base;
						int span, drive, brake, aim, hold, jump;
						bool ground;
						float cost = INF;
						Trace end{};

						Input action(int n) const
						{
							const bool hook = n > 0 && n <= hold;
							return Control{aim, -1000, n < brake ? -drive : drive, (n == 0 && ground) || n == jump, hook}.input();
						}
					};
					std::vector<Line> lines;
					for(const auto &b : backups)
					{
						int span = tick - b.tick;
						if(span < 24 || span > 60)
							continue;
						int count = 0;
						for(const auto &p : b.beam)
						{
							if(!p.s.spareJump() || p.s.onIce || p.s.pending || (c.launch && p.s.start < 0))
								continue;
							const float dx = c.pos(p.hint + 6).x - p.s.pos().x;
							const int drive = (std::abs(dx) > 8 ? dx : p.s.vel().x) < 0 ? -1 : 1;
							const bool ground = support(p.s);
							for(int jump = 0; jump <= std::min(span, 36); jump += 4)
							{
								lines.push_back({&p, span, drive, 0, 0, 0, jump, ground});
								for(int aim : {-1000, -500, 0, 500, 1000})
									for(int hold : {6, 14})
										lines.push_back({&p, span, drive, count ? 6 : 0, aim, hold, jump, ground});
							}
							if(++count == 3)
								break;
						}
					}
					if(lines.empty())
						return;
					run.parallel(int(lines.size()), [&](int i, int lane) {
						auto &line = lines[i];
						auto &w = *run.scratch[lane];
						if(!run.active() || !run.restore(w, *line.base->world))
							return;
						auto &s = line.end;
						s = line.base->s;
						for(int n = 0; n < line.span; ++n)
							if(!run.step(w, line.action(n)) || !c.f.capture(w, s) || s.finish >= 0 || s.pending || s.freeze || s.onIce)
								return;
						const int k = c.f.cell(s.pos());
						const float remaining = c.cost[k] + distance(s.pos(), c.f.center(k));
						if(remaining < best)
							line.cost = remaining - 3.f * dot(c.f.estimate(s).flow, s.vel());
					});
					run.account(0, int(lines.size()));
					std::stable_sort(lines.begin(), lines.end(), [](const auto &a, const auto &b) { return a.cost < b.cost; });
					const int limit = width / 6;
					parents.reserve(limit);
					std::unordered_map<Key, int, Hash> unique;
					for(const auto &line : lines)
					{
						if(int(parents.size()) >= limit || line.cost >= INF / 2 || !run.active())
							break;
						if(!unique.emplace(key(line.end), 1).second)
							continue;
						// Rebuild the exact history. Only the final one-tick edge is
						// pending, just like a normal action in the arrival layer.
						const auto &base = *line.base;
						auto &p = parents.emplace_back(State{base.id, base.hint, base.s, copy(*base.world)});
						for(int n = 0; n < line.span - 1; ++n)
						{
							const Input u = line.action(n);
							const int hook = p.s.core.m_HookState;
							if(run.failed || !run.step(*p.world, u) || !c.f.capture(*p.world, p.s))
							{
								run.failed = true;
								return;
							}
							history.push_back({p.id, 1, u, -1, samples.size()});
							if(drawing)
								samples.push_back(Sample::read(p.s, hook));
							p.id = int(history.size()) - 1;
							while(p.hint < c.finish && distance(c.pos(p.hint + 1), p.s.pos()) < distance(c.pos(p.hint), p.s.pos()))
								++p.hint;
						}
						auto &w = *run.scratch[0];
						const Input u = line.action(line.span - 1);
						Trace s = p.s;
						if(!run.restore(w, *p.world) || !run.step(w, u) || !c.f.capture(w, s) || !Plan::same(s, line.end))
						{
							run.failed = true;
							return;
						}
						auto &o = layer.pending.emplace_back(Proposal{&p, u, 1});
						o.end = s;
						if(weapons)
							o.gun = Load::read(w);
						rank(o, tick, local(w)->Core()->m_Tuning, support(s));
					}
				}
				// Don't collapse the beam onto the first pickup if its momentum
				// immediately carries it into freeze. Keep steering and firing on
				// the original branches until one has a real, controllable exit.
				bool canLeavePickup(const Proposal &o) const
				{
					auto &w = *run.scratch[0];
					if(!run.active() || !run.restore(w, *o.parent->world))
						return false;
					Trace s = o.parent->s;
					const auto idle = Control{}.input();
					for(int i = 0; i < o.count + Reach; ++i)
					{
						if(!run.step(w, i < o.count ? o.input : idle) || !c.f.capture(w, s) || s.onIce || s.immobilized() || s.live)
							return false;
						if(s.finish >= 0)
							break;
					}
					return true;
				}

				bool rewind(int &tick, int stalled)
				{
					if(backups.empty())
						return false;
					// Saturate only the arithmetic used for recovery width/offsets,
					// never the number of attempts that may restore a saved branch.
					if(retry < (INT_MAX - 64) / 16)
						++retry;
					for(auto &layer : calendar)
					{
						layer.pending.clear();
						recycle(layer.beam);
						recycle(layer.shots);
					}
					while(backups.size() > 1 && backups.back().tick > stalled - 16 - 8 * retry)
					{
						recycle(backups.back().beam);
						backups.pop_back();
					}
					tick = backups.back().tick;
					calendar[tick % calendar.size()].beam = std::move(backups.back().beam);
					backups.pop_back();
					return true;
				}

				Finished solve(const World &root, int begin)
				{
					if(begin < 0 || begin >= INT_MAX - 2 || size_t(begin) >= c.ref.path.size() || !prepare())
						return {};
					auto w = copy(root);
					w->AdvanceMapPhase(phase);
					Trace s;
					if(run.failed || !c.f.capture(*w, s))
						return {};
					for(int i = 0; i < begin; ++i)
						if(!run.active() || !run.step(*w, c.ref.inputs[i]) || !c.f.capture(*w, s) || !Plan::same(s, c.ref.path[i + 1]))
							return {};
					if(weapons)
					{
						bool shotgunAvailable = local(*w)->GetWeaponGot(WEAPON_SHOTGUN);
						for(auto *e = w->FindFirst(World::ENTTYPE_PICKUP); e; e = e->TypeNext())
						{
							auto *p = static_cast<CPickup *>(e);
							shotgunAvailable |= p->Type() == POWERUP_WEAPON && p->Subtype() == WEAPON_SHOTGUN;
						}
						if(shotgunAvailable)
							calendar.resize(16 + Reach + 1);
					}
					const auto worldBytes = w->SimulationMemoryUsageComparedTo(root);
					const int from = pass ? begin : 0;
					calendar[from % calendar.size()].beam.push_back({-1, from, s, std::move(w)});
					int closest = -1, tick = from, last = from, empty = 0;
					const int normalWidth = width;
					float best = INF, retryBest = INF;
					Trace nearest = s;
					bool restored = true;
					while(run.active() && tick < INT_MAX - 128 && history.size() < INT_MAX - 65536)
					{
						auto &l = calendar[tick % calendar.size()];
						if(!restored)
						{
							const Proposal *winner = nullptr;
							for(const auto &o : l.pending)
							{
								const bool exit = o.parent->s.pending && !o.end.pending;
								if(c.approach && o.end.finish < 0 && (!o.end.rifle || o.end.start < 0 || distance(o.end.pos(), c.pos(c.finish)) > 24.f || dot(o.end.vel(), c.at(c.finish).vel()) <= 0.f))
									continue;
								const bool collected = c.pickup >= 0 && o.gun.has(c.pickup) && (c.via < 0 || o.hint + 2 >= c.finish);
								if(o.end.finish < 0 && !c.upgraded(o.end) && !collected && !(exit && !pass))
									continue;
								if(winner && (o.end.start < winner->end.start || (o.end.start == winner->end.start && o.score >= winner->score)))
									continue;
								if(c.pickup >= 0 && o.gun.has(c.pickup) && o.end.finish < 0 && !canLeavePickup(o))
									continue;
								winner = &o;
							}
							if(winner)
								return extract(root, begin, winner->parent->id, winner->end, winner);
							recycle(l.shots);
							recycle(l.beam);
							std::vector<State> alternatives;
							reconsider(tick, best, l, alternatives);
							admit(l);
							recycle(alternatives);
							if(run.failed)
								return {};
						}
						restored = false;
						if(!pass)
						{
							for(const auto &p : l.beam)
							{
								const auto x = p.s.pos();
								const int k = c.f.cell(x);
								float remaining = c.cost[k] + distance(x, c.f.center(k));
								if(c.via >= 0)
									remaining = stations.back().arc - stations[p.hint].arc + distance(x, c.pos(p.hint));
								if((c.f.crossings || c.bypass >= 0) && (p.s.immobilized() || p.s.onIce || p.s.pending || p.s.live))
									continue;
								if(c.climb)
								{
									const float dx = std::abs(x.x - c.launch->drop.x);
									if(dx > 120 || x.y > c.launch->drop.y - 100.f)
										continue;
									remaining = x.y + 1.3f * dx + 6.f * std::abs(p.s.vel().x) + 1.2f * std::abs(p.s.vel().y);
								}
								if(remaining < best - 2.f)
								{
									best = remaining;
									last = tick;
									closest = p.id;
									nearest = p.s;
								}
							}
							if(c.climb && closest >= 0 && best < c.launch->peak.y + 6)
								break;
							if(retry && best < retryBest - 128)
							{
								retry = 0;
								width = normalWidth;
							}
						}
						if(crossingScore < INF && (tick >= closeAt || (l.beam.empty() && empty >= Reach - 1)))
							break;
						if(l.beam.empty() || empty >= Reach)
						{
							if(++empty >= Reach)
							{
								if(pass || c.climb || !rewind(tick, last))
									break;
								width = std::max(normalWidth, 64 + 16 * retry);
								retryBest = best;
								empty = 0;
								restored = true;
								continue;
							}
							++tick;
							continue;
						}
						empty = 0;
						constexpr int SaveInterval = 12, RecoveryWindow = 5;
						if(!pass && !c.climb && tick % SaveInterval == 0)
						{
							// Replaying an exhausted approach must consume checkpoints,
							// not recreate them. Only new progress reopens the window.
							const bool replaying = retry && best >= retryBest;
							const bool stalled = replaying ? tick - last >= RecoveryWindow * SaveInterval :
											 backups.size() >= RecoveryWindow && backups[backups.size() - RecoveryWindow].best <= best;
							if(stalled && crossingScore >= INF)
							{
								if(!rewind(tick, last))
									break;
								width = std::max(normalWidth, 64 + 16 * retry);
								retryBest = best;
								restored = true;
								continue;
							}
							if(!replaying && (backups.empty() || tick > backups.back().tick))
								save(l, tick, best);
						}
						const auto now = Time::now();
						if(drawing && tick > from && now >= run.nextVisual)
						{
							run.nextVisual = now + std::chrono::milliseconds(Preview::INTERVAL_MS);
							draw(l, begin, tick);
						}
						if(now >= run.nextPreview)
						{
							size_t worlds = spare.size();
							for(const auto &a : calendar)
								worlds += a.beam.size() + a.shots.size();
							for(const auto &a : backups)
								worlds += a.beam.size();
							run.storage = history.capacity() * sizeof(Edge) + samples.capacity() * sizeof(Sample) + jobs.capacity() * sizeof(Proposal) + worlds * worldBytes;
							if(!run.preview && !run.service)
								run.nextPreview = now + std::chrono::milliseconds(200);
							if(run.preview && tick > from)
							{
								const auto &lead = l.beam.front();
								auto prefix = extract(root, begin, lead.id, lead.s);
								if(!prefix.path.inputs.empty())
									run.preview(prefix.path, c.f.estimate(lead.s).distance);
								if(run.restart)
									return {};
							}
						}
						grow(tick++, l);
					}
					if(!run.restart && !run.failed && crossingScore < INF)
						return extract(root, begin, crossingParent, crossing.end, &crossing);
					if(pass || closest < 0 || run.restart || run.failed)
						return {};
					return extract(root, begin, closest, nearest);
				}
			};
		}

		// Replay from the immutable root, never from a selected window's scratch
		// world. Neither the UI nor the live input journal can see a partial write.
		bool verify(const Field &field, const World &root, const Plan &plan, PfChunkResult &out,
			const Window::Finished *burst = nullptr)
		{
			Run &run = field.run;
			const auto &ctx = run.context;
			if(plan.path.size() != plan.inputs.size() + 1 || plan.inputs.size() >= INT_MAX - 1 || run.obsolete())
				return false;
			auto world = std::make_unique<World>();
			if(!world->CopyWorldForSimulation(root))
				return false;
			world->AdvanceMapPhase(plan.phase);
			PfChunkResult replay;
			if(!ctx.LivePrefix && !world->MapTimeline().empty())
				replay.pMapTimeline = std::make_shared<const std::vector<SMapMotion>>(world->MapTimeline());
			replay.traj.reserve(plan.path.size());
			replay.inputs.reserve(plan.inputs.size());
			const size_t journal = burst ? burst->journal.size() : 0;
			if(journal > plan.inputs.size())
				return false;
			Trace s;
			if(!field.capture(*world, s) || !Plan::same(s, plan.path.front()))
				return false;
			replay.traj.push_back(s.pos());
			for(size_t i = 0; i < plan.inputs.size(); ++i)
			{
				if(s.finish >= 0 || run.obsolete() || (ctx.LivePrefix && run.cancelled()))
					return false;
				auto *tee = local(*world);
				const int previous = tee->GetLatestInput().m_Fire & 63;
				const int attack = tee->GetAttackTick();
				const int hook = s.core.m_HookState;
				const auto input = Run::command(*tee, plan.inputs[i]);
				const bool press = (input.m_Fire & 1) != 0;
				const int wanted = input.m_WantedWeapon - 1;
				const int weapon = tee->GetActiveWeapon();
				const bool jet = s.jetpack && weapon == WEAPON_GUN;
				const bool shot = press && !tee->GetReloadTimer();
				const int counter = press ? previous | 1 : (previous + (previous & 1)) & 63;
				if(input.m_PlayerFlags != PLAYERFLAG_PLAYING || input.m_Fire != counter ||
					(wanted != -1 && (!ctx.UseWeapons || !((wanted == WEAPON_GUN && s.jetpack) || wanted == WEAPON_SHOTGUN || wanted == WEAPON_GRENADE || wanted == WEAPON_LASER) || !tee->GetWeaponGot(wanted))) ||
					(press && (!ctx.UseWeapons || !tee->GetWeaponGot(weapon) || s.freeze ||
							  (!jet && ((previous & 1) || !shot || (weapon != WEAPON_GRENADE && weapon != WEAPON_SHOTGUN && weapon != WEAPON_LASER && weapon != WEAPON_NINJA))))))
					return false;
				if(!run.step(*world, input) || world->GameTick() != int64_t(ctx.SimStartTick) + int64_t(i) + 1 ||
					!field.capture(*world, s) || !Plan::same(s, plan.path[i + 1]))
					return false;
				auto *after = local(*world);
				if(after->GetAttackTick() != (shot ? world->GameTick() - 1 : attack))
					return false;
				if(i >= plan.inputs.size() - journal && !(Window::Load::read(*world) == burst->journal[i - (plan.inputs.size() - journal)]))
					return false;
				const auto &core = *after->Core();
				replay.inputs.push_back(input);
				replay.traj.push_back(core.m_Pos);
				replay.freezeTicks += after->m_FreezeTime > 0;
				if(ctx.LivePrefix)
				{
					replay.states.push_back({core.m_Pos, core.m_Vel, core.m_HookPos, core.m_HookDir,
						core.m_HookState, core.m_HookTick, core.m_Jumped, core.m_JumpedTotal});
					replay.freezes.push_back(after->m_FreezeTime);
				}
				if(hook != HOOK_GRABBED && core.m_HookState == HOOK_GRABBED)
				{
					replay.hookSegs.push_back({core.m_Pos, core.m_HookPos});
					if(ctx.LivePrefix)
						replay.hookTicks.push_back(int(i));
				}
			}
			const auto &end = *local(*world)->Core();
			replay.reachedFinish = s.finish >= 0;
			replay.ticksSimulated = int(replay.inputs.size());
			replay.endFreezeTime = local(*world)->m_FreezeTime;
			replay.endPos = end.m_Pos;
			replay.endVel = end.m_Vel;
			replay.endHookState = end.m_HookState;
			replay.endHookPos = end.m_HookPos;
			replay.endHookDir = end.m_HookDir;
			replay.endHookTick = end.m_HookTick;
			replay.endJumped = end.m_Jumped;
			replay.endJumpedTotal = end.m_JumpedTotal;
			out = std::move(replay);
			return true;
		}

		bool race(const Plan &p)
		{
			return !p.path.empty() && p.path.back().start >= 1 && p.path.back().finish > p.path.back().start &&
			       p.path.back().raceFinish == p.path.back().finish;
		}

		bool validRoot(CBotNet::PfAStarRunContext &ctx, World &world, int &inputs)
		{
			world.m_LocalClientId = ctx.LocalID;
			auto *tee = local(world);
			const auto *map = world.Collision();
			if(!tee || !map || world.GameTick() != ctx.SimStartTick || map->GetWidth() <= 0 || map->GetHeight() <= 0 ||
				map->GetWidth() > INT_MAX / map->GetHeight() || map->GetWidth() > INT_MAX / 32 || map->GetHeight() > INT_MAX / 32 ||
				((ctx.pForbiddenGrid || (!ctx.TargetValid && ctx.pCustomFinishGrid)) && (ctx.MapWidth != map->GetWidth() || ctx.MapHeight != map->GetHeight())))
				return false;
			if(ctx.TargetValid && (!std::isfinite(ctx.TargetPoint.x) || !std::isfinite(ctx.TargetPoint.y) ||
						      std::abs(ctx.TargetPoint.x) >= 1.e7f || std::abs(ctx.TargetPoint.y) >= 1.e7f ||
						      tee->GameLayerClipped(ctx.TargetPoint) || !std::isfinite(ctx.GoalRadius) || ctx.GoalRadius < 0 || ctx.GoalRadius >= 1.e7f))
				return false;
			const auto &core = *tee->Core();
			const auto &state = ctx.RootCore;
			if(core.m_Pos != state.Pos || core.m_Pos != tee->m_Pos || !std::isfinite(state.Pos.x) || !std::isfinite(state.Pos.y) ||
				std::abs(state.Pos.x) >= 1.e7f || std::abs(state.Pos.y) >= 1.e7f || core.m_Vel != state.Vel ||
				core.m_HookPos != state.HookPos || core.m_HookDir != state.HookDir || core.m_HookTick != state.HookTick ||
				core.m_HookState != state.HookState || core.m_Jumped != state.Jumped || core.m_JumpedTotal != ctx.RootJumpedTotal ||
				tee->m_FreezeTime != ctx.RootFreeze || core.m_ActiveWeapon < 0 || core.m_ActiveWeapon >= NUM_WEAPONS)
				return false;
			CCharacterFullState full;
			tee->SaveFullState(&full);
			inputs = full.m_NumInputs;
			ctx.RootCore.JumpedTotal = core.m_JumpedTotal;
			if(ctx.LivePrefix && ctx.pRtExternalInputs)
			{
				std::array<bool, MAX_CLIENTS> held{};
				const CBotNet::SRtPfExternalInput *prev = nullptr;
				for(const auto &entry : *ctx.pRtExternalInputs)
				{
					if(entry.ClientId < 0 || entry.ClientId >= MAX_CLIENTS || entry.ClientId == ctx.LocalID || entry.Tick < -1 ||
						held[entry.ClientId] || (prev && (entry.Tick < prev->Tick || (entry.Tick == prev->Tick && entry.ClientId <= prev->ClientId))))
						return false;
					held[entry.ClientId] = entry.Tick == -1;
					prev = &entry;
				}
			}
			return inputs >= 0 && inputs < INT_MAX;
		}

		// A live search can be overtaken by actual startup brakes. Start a new
		// frontier at their exact world, never prepend them to an old solution.
		struct Journal
		{
			Run &run;
			uint64_t epoch = 0;
			bool initialized = false, ready = false;
			std::vector<Input> required;

			bool sync(Plan *pSeed = nullptr)
			{
				const auto &ctx = run.context;
				if(!ctx.LivePrefix || !ctx.pOwner)
					return true;
				auto &owner = *ctx.pOwner;
				std::lock_guard<std::mutex> lock(owner.m_RtPfDataMutex);
				const auto &inputs = owner.m_RtPfInputs;
				const int played = owner.m_RtPfPlayIdx;
				if(run.cancelled() || owner.m_RtPfAnchorTick != ctx.SimStartTick || (initialized && epoch != owner.m_RtPfEpoch) ||
					played < 0 || size_t(played) > inputs.size() || inputs.size() >= INT_MAX - 1 ||
					(!owner.m_RtPfReady && (!owner.m_RtPfAnchorPosted || size_t(played) != owner.m_RtPfStartupInputs.size())))
					return false;
				epoch = owner.m_RtPfEpoch;
				initialized = true;
				ready = owner.m_RtPfReady;
				const size_t keep = std::min(inputs.size(), size_t(played) + (owner.m_RtPfReady ? std::max(0, ctx.RtCommitTicks) : 0));
				if(keep < required.size())
					return false;
				for(size_t i = 0; i < keep; ++i)
					if((i < required.size() && std::memcmp(&inputs[i], &required[i], sizeof(Input))) ||
						(!owner.m_RtPfReady && std::memcmp(&inputs[i], &owner.m_RtPfStartupInputs[i], sizeof(Input))))
						return false;
				required.assign(inputs.begin(), inputs.begin() + keep);
				// A new live beam must catch up with playback. Continue from the
				// verified buffer, not just the few protected ticks ahead of the tee.
				// The optional tail is a seed only; it never extends the commit fence.
				if(pSeed)
					pSeed->inputs.assign(inputs.begin(), ready ? inputs.end() : inputs.begin() + keep);
				return true;
			}
			bool matches(const PfChunkResult &result) const
			{
				return required.size() <= result.inputs.size() &&
				       (required.empty() || !std::memcmp(required.data(), result.inputs.data(), required.size() * sizeof(Input)));
			}
			bool seed(const World &root, const Field &field, Plan &plan) const
			{
				if(plan.inputs.empty())
					return true;
				auto w = std::make_unique<World>();
				if(!w->CopyWorldForSimulation(root))
					return false;
				Trace s = plan.path.back();
				for(const auto &input : plan.inputs)
				{
					const auto packet = Run::command(*local(*w), input);
					if(run.cancelled() || s.finish >= 0 || std::memcmp(&packet, &input, sizeof(Input)) ||
						!run.step(*w, input) || !field.capture(*w, s))
						return false;
					plan.path.push_back(s);
				}
				return true;
			}
		};

		struct Policy
		{
			const bool natural, live, persistent;
			const int effort, initialWidth;
			explicit Policy(const CBotNet::PfAStarRunContext &context) :
				natural(!context.TargetValid && !context.pCustomFinishGrid), live(context.LivePrefix), persistent(natural && !live && context.Effort == 6), effort(std::clamp(context.Effort, 0, 5)), initialWidth(live ? 24 + effort * 4 : 32 + effort * 8) {}
			bool alternateSeed(bool supplies) const { return !live && !supplies && effort > 0 && initialWidth > 32; }
			bool alternateSupplies(bool supplies) const { return !live && supplies && effort > 0; }
		};

		// Progress owns no route. Tab previews contain geometry only. Live input
		// publication requires a separate continuous replay and journal check.
		using StatsSink = std::function<void(CBotNet::SPfUiStats &, const PfChunkResult &)>;

		class Progress
		{
			Run &m_Run;
			const Field &m_Field;
			const World &m_Root;
			Journal &m_Journal;
			const StatsSink &m_Stats;

		public:
			using Phase = CBotNet::SPfUiStats::ERacelinePhase;
			Phase phase = Phase::RETAKE;
			int pass = 1;

			Progress(Run &run, const Field &field, const World &root, Journal &journal, const StatsSink &stats) :
				m_Run(run), m_Field(field), m_Root(root), m_Journal(journal), m_Stats(stats) {}

			void show(const PfChunkResult &route, const Trace &end, float remaining) const
			{
				auto &ctx = m_Run.context;
				auto *owner = ctx.pOwner;
				if(m_Run.obsolete())
					return;
				if(ctx.pDataMutex)
				{
					std::lock_guard<std::mutex> lock(*ctx.pDataMutex);
					if(ctx.pExpandCount)
						*ctx.pExpandCount = m_Run.expanded;
					if(ctx.pRootH)
						*ctx.pRootH = m_Run.initial;
					if(ctx.pBestH)
						ctx.pBestH->store(remaining, std::memory_order_relaxed);
					if(ctx.LegacyPreview && owner)
					{
						owner->m_PfVPath = route.traj;
						owner->m_PfVHookSegs = route.hookSegs;
					}
					if(ctx.pPreviewPath && (!ctx.pPreviewMutex || ctx.pPreviewMutex == ctx.pDataMutex))
						*ctx.pPreviewPath = route.traj;
				}
				if(ctx.pPreviewPath && ctx.pPreviewMutex && ctx.pPreviewMutex != ctx.pDataMutex)
				{
					std::lock_guard<std::mutex> lock(*ctx.pPreviewMutex);
					if(!m_Run.obsolete())
						*ctx.pPreviewPath = route.traj;
				}
				if(!owner || !ctx.InfoRunId)
					return;
				CBotNet::SPfUiStats stats;
				stats.RunId = ctx.InfoRunId;
				stats.GenerationTime = std::chrono::duration<double>(Time::now() - m_Run.began).count();
				stats.Expansions = m_Run.expanded;
				stats.Nodes = m_Run.nodes;
				stats.Time = route.ticksSimulated / 50.0;
				stats.Started = end.start >= 0;
				stats.ReachedFinish = end.raceFinish >= 0;
				stats.RacelinePhase = phase;
				stats.RetakePass = pass;
				if(stats.ReachedFinish && ctx.UseWeapons)
					stats.VerifiedShots = end.shots;
				if(stats.Started)
					stats.RaceTime = ((stats.ReachedFinish ? end.raceFinish : route.ticksSimulated + 1) - end.start) / 50.0;
				if(m_Run.initial > 0 && m_Run.initial < INF / 2)
				{
					stats.TotalTiles = int(std::min(double(INT_MAX), std::ceil(m_Run.initial / 32.0)));
					stats.Percent = 100.f * std::clamp(1.f - remaining / m_Run.initial, 0.f, 1.f);
					stats.DoneTiles = int(std::round(stats.TotalTiles * (stats.Percent / 100.0)));
				}
				if(route.reachedFinish)
					stats.Percent = 100.f;
				stats.MemoryBytes = m_Run.storage + m_Root.SimulationMemoryUsageComparedTo(*ctx.pBaseWorld) +
						    m_Field.dist.capacity() * sizeof(float) + m_Field.aim.capacity() * sizeof(int) + m_Field.open.capacity() +
						    m_Field.enter.capacity() + m_Field.frozen.capacity() + (m_Field.depth.capacity() + m_Field.shore.capacity()) * sizeof(int) + m_Field.blocked.capacity() + m_Field.paintedFinish.capacity() +
						    m_Field.stopperNear.capacity() + (m_Field.surfaceIndex ? m_Field.surfaceIndex->bytes() : 0);
				for(int i = 0; i < m_Run.lanes; ++i)
					stats.MemoryBytes += m_Run.scratch[i]->SimulationMemoryUsageComparedTo(*ctx.pBaseWorld);
				m_Stats(stats, route);
			}

			void publish(const PfChunkResult &route, const Trace &end, float remaining) const
			{
				const auto &ctx = m_Run.context;
				if(ctx.LivePrefix && ctx.pOwner)
					ctx.pOwner->RtPfPublishVerifiedPrefix(m_Run.context, route);
				show(route, end, remaining);
			}

			void livePreview(const Plan &plan, float remaining)
			{
				if(!m_Run.context.LivePrefix || m_Run.cancelled() || plan.inputs.empty())
					return;
				m_Run.nextPreview = Time::now() + std::chrono::milliseconds(8);
				PfChunkResult replay;
				if(!verify(m_Field, m_Root, plan, replay))
					return;
				if(m_Run.context.pOwner && (!m_Journal.sync() || !m_Journal.matches(replay)))
				{
					m_Run.restart = true;
					return;
				}
				publish(replay, plan.path.back(), remaining);
			}
		};

		// A complete search attempt owns its launch, supply and capability goals.
		// No flag leaks from an alternate attempt into the incumbent's strategy.
		class Construction
		{
			const Field &m_Field;
			World &m_Root;
			Journal &m_Journal;
			Progress &m_Progress;
			std::unique_ptr<Geometry> &m_Geometry;
			const Policy &m_Policy;
			const int m_Width;
			Window::Finished m_Candidate;
			Window::Opportunity m_Supply;
			bool m_Launch = false;

			Run &run() const { return m_Field.run; }
			Plan &path() { return m_Candidate.path; }
			bool active() const { return run().active(); }

			// Geometry only schedules a trial. The same full-world solver tests
			// contacts, including the entire prefix, under one global phase.
			int phaseStride(const Window::Course &course) const
			{
				if(m_Policy.live)
					return 0;
				for(auto object : m_Root.MapTimeline())
				{
					if(!object.Moving())
						continue;
					const auto config = m_Root.PredictionConfig();
					int reach = object.m_Kind >= ENTITY_DRAGGER_WEAK ? config.m_SvDraggerRange : config.m_PlasmaRange;
					if(object.IsLight())
						reach = object.m_MaxLength;
					else if(object.m_Kind < 0)
						reach = 20;
					const float radius = reach + CCharacterCore::PhysicalSize() + 16.f;
					const bool movingBase = object.m_Vel != vec2(0, 0);
					constexpr int interval = int(SERVER_TICK_SPEED * .15f);
					if(movingBase)
					{
						object.Advance(m_Field.map, course.ref.phase);
						object.Advance(m_Field.map, int((course.ref.inputs.size() + m_Root.GameTick() % interval) / interval));
					}
					for(int i = 0; i <= course.finish; ++i)
					{
						if(movingBase && i && i % interval == 0)
							object.Advance(m_Field.map, 1);
						if(distance(object.m_Pos, course.pos(i)) <= radius)
							return object.m_Turn ? std::max(1, 45 / std::abs(object.m_Turn)) : 1;
					}
				}
				return 0;
			}

			bool leg(const std::vector<float> &cost, bool climb = false, int pickup = -1, bool freeSteering = false)
			{
				Window::Course course(m_Field, path(), cost);
				course.launch = m_Launch && (climb || !m_Supply.beforeStart || pickup < 0) ? m_Geometry.get() : nullptr;
				course.climb = climb;
				course.pickup = pickup;
				std::vector<vec2> steering;
				if(!course.trace(freeSteering ? &steering : nullptr))
					return false;
				const int stride = phaseStride(course);
				if(stride && pickup == WEAPON_SHOTGUN && !course.portal && m_Field.cell(course.points.back()) == m_Supply.cell)
				{
					// Don't accept a pickup between the arms without planning an exit.
					course.extendPickup(m_Supply.cell);
					course.finish = int(course.points.size()) - 1;
				}
				Window::Finished next;
				if(!steering.empty())
				{
					Window::Course aim(m_Field, path(), cost);
					aim.launch = course.launch;
					aim.finish = course.finish;
					aim.points = std::move(steering);
					Window::Retake trial(std::move(aim), 0, m_Width);
					next = trial.solve(m_Root, int(path().inputs.size()));
				}
				auto crossed = [](const Plan &plan) {
					if(plan.path.size() < 2)
						return false;
					const auto &before = plan.path[plan.path.size() - 2];
					const auto &after = plan.path.back();
					return (before.pending && !after.pending) || (before.immobilized() && !after.immobilized());
				};
				// Stop must keep the verified prefix from the current attempt.
				if((!race(next.path) || stride) && active())
				{
					const int gate = m_Field.cell(course.pos(course.finish));
					const int step = course.frontier && m_Field.shore[gate] >= 0 ? m_Field.shore[gate] - gate : 0;
					const int begin = int(path().inputs.size());
					auto completed = [&](const Window::Finished &trial) {
						if(trial.path.path.empty())
							return false;
						if(trial.path.path.back().finish >= 0)
							return true;
						if(pickup < 0)
							return crossed(trial.path);
						return !trial.journal.empty() && trial.journal.back().has(pickup);
					};
					const int trials = stride ? 2 + m_Policy.effort : 1;
					for(int i = 0; i < trials && active(); ++i)
					{
						const int offset = i * stride;
						if(path().phase > INT_MAX - offset)
							break;
						Window::Retake solver(i + 1 == trials ? std::move(course) : course, 0, m_Width);
						solver.phase = path().phase + offset;
						auto trial = solver.solve(m_Root, begin);
						if(std::abs(step) == 1 && active() && !trial.path.path.empty() && trial.path.path.back().finish < 0 && !crossed(trial.path))
						{
							Window::Retake fast(std::move(solver.c), 0, m_Width);
							fast.phase = solver.phase;
							fast.launchDir = step;
							auto attempt = fast.solve(m_Root, begin);
							if(completed(attempt))
								trial = std::move(attempt);
						}
						if(!stride || next.path.path.empty())
							next = std::move(trial);
						else if(completed(trial))
						{
							const auto elapsed = [](const Plan &p) { return int(p.inputs.size()) - std::max(0, p.path.back().start); };
							if(!completed(next) || (race(trial.path) != race(next.path) ? race(trial.path) : elapsed(trial.path) < elapsed(next.path)))
								next = std::move(trial);
						}
					}
				}
				if(next.path.inputs.size() <= path().inputs.size())
					return false;
				const bool acquired = pickup < 0 || (!next.journal.empty() && next.journal.back().has(pickup));
				const bool advanced = crossed(next.path);
				if(pickup < 0 || acquired || next.path.path.back().finish >= 0 || !active())
					m_Candidate = std::move(next);
				return pickup >= 0 ? acquired : advanced;
			}

			void collect()
			{
				m_Progress.phase = Progress::Phase::RETAKE;
				if(m_Supply.weapon == WEAPON_GRENADE)
					m_Progress.phase = Progress::Phase::GRENADE;
				else if(m_Supply.weapon == WEAPON_SHOTGUN)
					m_Progress.phase = Progress::Phase::SHOTGUN;
				const bool acquired = leg(m_Geometry->walk(m_Supply.cell, !m_Supply.beforeStart, true), false, m_Supply.weapon);
				if(!acquired || m_Supply.weapon != WEAPON_LASER || m_Policy.live || path().path.back().start < 0 || path().path.back().finish >= 0)
					return;
				// Improve the approach before committing to a particular ricochet.
				// The rest of the race is built from the resulting native world.
				const vec2 exit = path().path.back().pos();
				for(int pass = 1; pass <= m_Policy.effort && active(); ++pass)
				{
					Window::Course aim(m_Field, path(), m_Field.dist);
					aim.approach = true;
					aim.finish = aim.via = int(path().inputs.size());
					aim.pickup = WEAPON_LASER;
					Window::Retake solver(std::move(aim), pass, 104);
					auto branch = solver.solve(m_Root, 0);
					if(branch.path.path.empty())
						continue;
					const auto &end = branch.path.path.back();
					if(end.rifle && end.start >= 0 && end.finish < 0 && distance(end.pos(), exit) <= 32.f &&
						int(branch.path.inputs.size()) - end.start < int(path().inputs.size()) - path().path.back().start)
						m_Candidate = std::move(branch);
				}
			}

			void capability()
			{
				const auto &s = path().path.back();
				if(!m_Policy.natural || s.finish >= 0 || s.jumpLimit >= 2 || s.endless || s.freeze || s.pending || !active())
					return;
				std::vector<std::pair<int, int>> options;
				for(int i = 0; i < m_Field.w * m_Field.h; ++i)
				{
					if(!m_Field.open[i] || m_Field.enter[i] || m_Field.frozen[i] || m_Field.map.GetSwitchType(m_Field.physical(i)) != TILE_JUMP)
						continue;
					const int n = m_Field.map.GetSwitchDelay(m_Field.physical(i));
					if(n >= 2 && n != 255 && m_Field.dist[i] < INF / 2)
						options.emplace_back(i, n);
				}
				if(options.empty())
					return;
				if(!m_Geometry)
					m_Geometry = std::make_unique<Geometry>(m_Field, s.pos());
				const int start = m_Field.cell(s.pos());
				const auto access = m_Geometry->walk(start, true);
				float best = INF;
				int target = -1, power = 0;
				for(auto [k, n] : options)
				{
					const float cost = access[k] + m_Field.dist[k];
					if(cost < best && cost <= m_Field.dist[start] + 2.f * float(local(m_Root)->Core()->m_Tuning.m_HookLength))
					{
						target = k;
						power = n;
						best = cost;
					}
				}
				if(target < 0)
					return;
				const auto costs = m_Geometry->walk(target, true, true);
				Window::Course course(m_Field, path(), costs);
				course.jumpGoal = power;
				if(!course.trace())
					return;
				Window::Retake solver(std::move(course), 0, m_Width);
				auto next = solver.solve(m_Root, int(path().inputs.size()));
				if(next.path.inputs.size() <= path().inputs.size())
					return;
				const auto &end = next.path.path.back();
				if(end.finish >= 0 || ((end.endless || end.jumpLimit >= power) && !end.freeze && !end.onIce && !end.pending))
					m_Candidate = std::move(next);
			}

			void finish()
			{
				// Max compares two independent seeds. Give the wide beam free
				// steering on a direct dry race; keep the checked corridor for
				// recovery, the narrow seed and every portal or freeze leg.
				bool direct = m_Policy.natural && m_Policy.effort == 5 && m_Width == m_Policy.initialWidth && m_Policy.alternateSeed(m_Supply.cell >= 0);
				while(path().path.back().finish < 0 && active())
				{
					if(!leg(m_Field.dist, false, -1, direct))
						break;
					direct = false;
				}
			}

		public:
			Construction(const Field &field, World &root, Journal &journal, Progress &progress,
				std::unique_ptr<Geometry> &geometry, const Policy &policy, int width) :
				m_Field(field), m_Root(root), m_Journal(journal), m_Progress(progress), m_Geometry(geometry), m_Policy(policy), m_Width(width) {}

			struct Outcome
			{
				Window::Finished candidate;
				bool supplies = false;
			};

			Window::Finished resupply(const Plan &reference, int begin, const Window::Opportunity &supply, bool afterShotgun = false)
			{
				path().phase = reference.phase;
				path().inputs.assign(reference.inputs.begin(), reference.inputs.begin() + begin);
				path().path.assign(reference.path.begin(), reference.path.begin() + begin + 1);
				auto world = std::make_unique<World>();
				if(!world->CopyWorldForSimulation(m_Root) || !path().replay(*world, m_Field) || !active())
					return {};
				const auto load = Window::Load::read(*world);
				if(load.has(supply.weapon) || (afterShotgun && !load.has(WEAPON_SHOTGUN)))
					return {};
				m_Supply = supply;
				collect();
				if(m_Candidate.journal.empty() || !m_Candidate.journal.back().has(supply.weapon) ||
					(afterShotgun && !m_Candidate.journal.back().has(WEAPON_SHOTGUN)))
					return {};
				finish();
				return std::move(m_Candidate);
			}

			Window::Finished bypass(const Plan &reference, const Window::Bypass &cut)
			{
				if(!m_Geometry || cut.begin < 0 || !active())
					return {};
				// Replay our own prefix from the original root, never transplant
				// a character from a different tick or splice the old suffix.
				path().phase = reference.phase;
				path().inputs.assign(reference.inputs.begin(), reference.inputs.begin() + cut.begin);
				path().path.assign(reference.path.begin(), reference.path.begin() + cut.begin + 1);
				auto cost = m_Geometry->walk(cut.entry, true, true);
				Window::Course course(m_Field, path(), cost);
				if(!course.trace() || course.portal || m_Field.cell(course.pos(course.finish)) != cut.entry)
					return {};
				course.frontier = true;
				course.bypass = cut.exit;
				const auto direction = normalize(m_Field.center(cut.exit) - m_Field.center(cut.entry));
				course.points.push_back(m_Field.center(cut.entry) + direction * 15.f);
				++course.finish;
				{
					Window::Retake solver(std::move(course), 0, m_Width);
					m_Candidate = solver.solve(m_Root, cut.begin);
				}
				if(!race(path()))
				{
					if(path().path.size() < 2 || !path().path[path().path.size() - 2].immobilized() || path().path.back().immobilized())
						return {};
					finish();
				}
				return std::move(m_Candidate);
			}

			Outcome build(Plan prefix, bool supplies)
			{
				m_Candidate.path = std::move(prefix);
				if(path().path.back().finish >= 0)
					return {std::move(m_Candidate)};
				// Missing mobility is a prerequisite, not an optional weapon detour.
				// Choose supplies from the real state after acquiring that capability.
				capability();
				if(!active() || path().path.back().finish >= 0)
					return {std::move(m_Candidate)};
				if(m_Geometry && supplies)
				{
					auto world = std::make_unique<World>();
					if(!world->CopyWorldForSimulation(m_Root) || !path().replay(*world, m_Field))
						return {};
					m_Supply.choose(*world, *m_Geometry, path().path.back());
				}
				m_Launch = m_Geometry && m_Geometry->sign && !m_Journal.ready && path().path.back().start < 0;
				if(m_Supply.beforeStart && active())
					collect();
				const size_t launchBegin = path().inputs.size();
				if(m_Launch && path().path.back().start < 0 && path().path.back().finish < 0 && active())
				{
					m_Progress.phase = Progress::Phase::RETAKE;
					leg(m_Geometry->altitude, true);
				}
				const bool climbed = path().inputs.size() > launchBegin;
				if(m_Supply.cell >= 0 && !m_Supply.beforeStart && path().path.back().finish < 0 && active())
					collect();
				m_Progress.phase = !m_Candidate.journal.empty() && m_Candidate.journal.back().has(WEAPON_GRENADE) ? Progress::Phase::RETAKE_GRENADE : Progress::Phase::RETAKE;
				capability();
				finish();
				if(climbed && path().path.back().start < 0 && path().path.back().finish < 0 && active())
				{
					if(!m_Journal.sync() || m_Journal.required.size() > launchBegin)
					{
						run().restart = true;
						return {std::move(m_Candidate), m_Supply.cell >= 0};
					}
					m_Launch = false;
					path().inputs.resize(launchBegin);
					path().path.resize(launchBegin + 1);
					if(m_Candidate.journal.size() > launchBegin)
						m_Candidate.journal.resize(launchBegin);
					m_Progress.phase = Progress::Phase::RETAKE;
					finish();
				}
				return {std::move(m_Candidate), m_Supply.cell >= 0};
			}
		};

		// Only this store may replace the executable route. A private seed is not
		// an incumbent: retaining it and publishing it are separate decisions made
		// after one original-root verification, never two speculative callbacks.
		class Solutions
		{
			const Field &m_Field;
			const World &m_Root;
			Journal &m_Journal;
			Progress &m_Progress;
			PfChunkResult m_Packet;
			Trace m_End;

			Run &run() const { return m_Field.run; }
			static bool faster(const Plan &a, const Trace &b)
			{
				return race(a) && a.path.back().finish - a.path.back().start < b.finish - b.start;
			}

			bool validate(const Window::Finished &candidate, PfChunkResult &packet)
			{
				return verify(m_Field, m_Root, candidate.path, packet, &candidate) && m_Journal.sync() && m_Journal.matches(packet);
			}

		public:
			enum class Role
			{
				Initial,
				Seed,
				Refinement,
				Alternative
			};
			Solutions(const Field &field, const World &root, Journal &journal, Progress &progress) :
				m_Field(field), m_Root(root), m_Journal(journal), m_Progress(progress) {}

			bool submit(const Window::Finished &candidate, Role role, const Plan *working = nullptr)
			{
				if(role == Role::Initial)
				{
					if(candidate.path.path.empty() || (candidate.path.inputs.empty() && candidate.path.path.front().finish < 0) ||
						!verify(m_Field, m_Root, candidate.path, m_Packet, &candidate) || !m_Journal.sync())
						return false;
					if(!m_Journal.matches(m_Packet))
					{
						run().restart = true;
						m_Packet = {};
						return false;
					}
					m_End = candidate.path.path.back();
					return true;
				}
				if(!race(candidate.path) || run().failed || run().obsolete() || run().restart)
					return false;
				const bool publish = faster(candidate.path, m_End);
				const bool retain = role == Role::Seed || (role == Role::Refinement && working && race(*working) && faster(candidate.path, working->path.back()));
				if(!publish && !retain)
					return false;
				PfChunkResult packet;
				if(!validate(candidate, packet))
					return false;
				if(publish)
				{
					m_Packet = std::move(packet);
					m_End = candidate.path.path.back();
					m_Progress.publish(m_Packet, m_End, 0.f);
				}
				return true;
			}

			void show() const
			{
				m_Progress.show(m_Packet, m_End, m_Packet.reachedFinish ? 0.f : m_Field.estimate(m_End).distance);
			}
			void publish() const
			{
				m_Progress.publish(m_Packet, m_End, m_Packet.reachedFinish ? 0.f : m_Field.estimate(m_End).distance);
			}
			void refresh()
			{
				auto &ctx = run().context;
				const bool refill = ctx.LivePrefix && ctx.LiveBufferLimit > 0 && ctx.pOwner;
				run().nextPreview = Time::now() + std::chrono::milliseconds(refill ? 5 : 200);
				if(refill)
					ctx.pOwner->RtPfPublishVerifiedPrefix(ctx, m_Packet);
				else
					show();
			}
			bool compatible() const { return m_Journal.sync() && m_Journal.matches(m_Packet); }
			PfChunkResult take() { return std::move(m_Packet); }
		};

		class Planner
		{
			CBotNet::PfAStarRunContext &m_Context;
			const StatsSink &m_Stats;

			static bool seed(const World &root, const Field &field, Journal &journal, const Trace &origin, Plan &plan)
			{
				plan = {};
				plan.path.push_back(origin);
				return journal.sync(&plan) && journal.seed(root, field, plan);
			}

		public:
			Planner(CBotNet::PfAStarRunContext &context, const StatsSink &stats) : m_Context(context), m_Stats(stats) {}

			bool execute(PfChunkResult &result)
			{
				Run run(m_Context);
				Journal journal{run};
				auto root = std::make_unique<World>();
				if(!journal.sync() || !root->CopyWorldForSimulation(*m_Context.pBaseWorld) || !validRoot(m_Context, *root, run.rootInputs))
					return false;
				root->m_WorldConfig.m_PredictEvents = false;
				root->m_PredictedEvents.clear();
				const SPfSearchGrid bounds(*root->Collision(), m_Context);
				if(bounds.m_Width > INT_MAX / bounds.m_Height)
					return false;
				Field field(run, *root);
				Trace origin;
				if(run.cancelled() || !field.capture(*root, origin))
					return false;
				run.initial = field.estimate(origin).distance;
				if(origin.finish < 0 && run.initial >= INF / 2 && !origin.immobilized() && !origin.onIce && !origin.pending)
					return false;
				const Policy policy(m_Context);
				std::unique_ptr<Geometry> geometry;
				if(policy.natural && origin.finish < 0 && (origin.start < 0 || m_Context.UseWeapons))
				{
					geometry = std::make_unique<Geometry>(field, origin.pos());
					if(origin.start < 0 && geometry->sign)
					{
						const auto shafts = alternatives(*geometry, origin.pos());
						if(!shafts.empty())
							geometry = std::make_unique<Geometry>(variant(*geometry, shafts.front()));
					}
				}
				Progress progress(run, field, *root, journal, m_Stats);
				Solutions solutions(field, *root, journal, progress);
				// The callbacks are scoped to this workflow; workers never invoke them.
				if(policy.live)
					run.preview = [&](const Plan &plan, float remaining) { progress.livePreview(plan, remaining); };
				else if(m_Context.LegacyPreview || m_Context.pPreviewPath || m_Context.InfoRunId)
					run.visual = [&](const PfChunkResult &line, const Trace &end, float remaining) { progress.show(line, end, remaining); };
				Plan working;
				bool supplies = false;
				do
				{
					run.restart = false;
					if(!seed(*root, field, journal, origin, working))
						return false;
					Construction builder(field, *root, journal, progress, geometry, policy, policy.initialWidth);
					auto first = builder.build(std::move(working), m_Context.UseWeapons);
					if(run.restart)
						continue;
					// A pickup can leave the tee in a pocket with no continuation.
					// Retry without the detour from the same root and protected inputs.
					if(policy.natural && first.supplies && (first.candidate.path.path.empty() || first.candidate.path.path.back().finish < 0) && run.active())
					{
						Plan prefix;
						if(!seed(*root, field, journal, origin, prefix))
							return false;
						Construction direct(field, *root, journal, progress, geometry, policy, policy.initialWidth);
						auto retry = direct.build(std::move(prefix), false);
						if(run.restart)
							continue;
						if(!retry.candidate.path.path.empty() && (retry.candidate.path.path.back().finish >= 0 || first.candidate.path.inputs.empty() || run.cancelled()))
							first = std::move(retry);
					}
					if(!solutions.submit(first.candidate, Solutions::Role::Initial))
					{
						if(run.restart)
							continue;
						return false;
					}
					supplies = first.supplies;
					working = std::move(first.candidate.path);
				} while(run.restart && !run.cancelled());
				if(run.restart || run.obsolete() || (policy.live && run.cancelled()))
					return false;
				solutions.publish();
				if(policy.natural && race(working) && run.active())
				{
					run.preview = {};
					run.visual = {};
					run.service = [&]() { solutions.refresh(); };
					const bool alternateSeed = policy.alternateSeed(supplies);
					const bool laser = !policy.live && policy.effort && geometry && std::any_of(working.path.begin(), working.path.end(), [](const auto &s) { return s.rifle; });
					const bool converge = (alternateSeed || laser) && policy.effort == 5;
					if(alternateSeed && run.active())
					{
						Plan prefix;
						if(seed(*root, field, journal, origin, prefix))
						{
							Construction builder(field, *root, journal, progress, geometry, policy, 32);
							auto alternate = builder.build(std::move(prefix), false);
							// Max refines the faster verified race, not necessarily the last one built.
							if(solutions.submit(alternate.candidate, converge ? Solutions::Role::Alternative : Solutions::Role::Seed))
								working = std::move(alternate.candidate.path);
						}
					}
					if(!policy.live && policy.effort && geometry && m_Context.UseWeapons && (field.crossings || field.map.TeleLayer()))
					{
						// Both single-weapon trials start from the same direct route.
						Plan improved;
						std::vector<int> tried;
						while(run.active())
						{
							Window::Opportunity supply;
							const int begin = supply.downstream(*geometry, working, working.path.back().start, tried);
							if(supply.cell < 0 || !run.active())
								break;
							tried.push_back(supply.cell);
							++progress.pass;
							Construction builder(field, *root, journal, progress, geometry, policy, policy.initialWidth);
							auto candidate = builder.resupply(working, begin, supply);
							const bool won = solutions.submit(candidate, Solutions::Role::Alternative);
							if(supply.weapon == WEAPON_SHOTGUN && race(candidate.path) && run.active() &&
								!candidate.journal.empty() && !candidate.journal.back().has(WEAPON_GRENADE))
							{
								// A slower shotgun route is still a useful private seed. Keep
								// its pickup when choosing the start of the grenade detour.
								int first = begin;
								while(first < int(candidate.journal.size()) && !candidate.journal[first].has(WEAPON_SHOTGUN))
									++first;
								Window::Opportunity grenade;
								const int next = grenade.downstream(*geometry, candidate.path, first + 1, {}, WEAPON_GRENADE);
								if(grenade.cell >= 0 && run.active() && (won || solutions.submit(candidate, Solutions::Role::Seed)))
								{
									++progress.pass;
									Construction chain(field, *root, journal, progress, geometry, policy, policy.initialWidth);
									auto both = chain.resupply(candidate.path, next, grenade, true);
									if(solutions.submit(both, Solutions::Role::Alternative))
									{
										improved = std::move(both.path);
										continue;
									}
								}
							}
							if(won)
								improved = std::move(candidate.path);
						}
						if(race(improved))
							working = std::move(improved);
					}
					if(laser)
					{
						// A successful cut changes every later approach. Recompute the
						// openings from that verified race, past the new thaw.
						std::vector<Window::Bypass> tried;
						int keep = int(journal.required.size());
						while(run.active() && solutions.compatible())
						{
							bool improved = false;
							for(const auto &cut : Window::Bypass::openings(field, working, keep))
							{
								if(!run.active())
									break;
								if(std::any_of(tried.begin(), tried.end(), [&](const auto &other) { return cut.overlaps(field, other); }))
									continue;
								tried.push_back(cut);
								++progress.pass;
								field.trialIce = true;
								Construction builder(field, *root, journal, progress, geometry, policy, policy.initialWidth);
								auto candidate = builder.bypass(working, cut);
								if(!solutions.submit(candidate, Solutions::Role::Alternative))
									continue;
								working = std::move(candidate.path);
								keep = cut.begin;
								while(keep < int(working.inputs.size()) && !working.path[keep].immobilized())
									++keep;
								while(keep < int(working.inputs.size()) && working.path[keep].immobilized())
									++keep;
								improved = true;
								break;
							}
							if(!improved)
								break;
						}
					}
					// Once aim spacing is fixed, only the fan phase changes between
					// passes. Try each phase on the same line before declaring convergence.
					using Variation = Window::Retake::Variation;
					Variation variation = Variation::Standard;
					int triedPhases = 0;
					for(int pass = 1; policy.persistent ? triedPhases < 5 : pass <= policy.effort || (converge && triedPhases < Window::Retake::FanPhases); ++pass)
					{
						if(!run.active() || pass >= INT_MAX - 1 || !solutions.compatible() || journal.required.size() >= working.inputs.size())
							break;
						++progress.pass;
						const bool launcher = std::any_of(working.inputs.begin(), working.inputs.end(), [](const Input &input) { return input.m_WantedWeapon == WEAPON_GRENADE + 1; });
						progress.phase = launcher ? Progress::Phase::RETAKE_GRENADE : Progress::Phase::RETAKE;
						solutions.show();
						Window::Course course(field, working, field.dist);
						course.finish = int(working.inputs.size());
						Window::Retake solver(std::move(course), pass, 104);
						solver.variation = variation;
						auto next = solver.solve(*root, int(journal.required.size()));
						if(solutions.submit(next, Solutions::Role::Refinement, &working))
						{
							working = std::move(next.path);
							triedPhases = 0;
							variation = Variation::Standard;
						}
						else if(policy.persistent || pass >= Window::Retake::FineAimPass)
						{
							++triedPhases;
							// Max gets one trial per variation after the regular fan converges.
							// Persistent still stops after five consecutive misses.
							if(!policy.live && policy.effort == 5 && triedPhases >= Window::Retake::FanPhases && variation != Variation::Combined)
							{
								variation = static_cast<Variation>(int(variation) + 1);
								if(!policy.persistent)
									--triedPhases;
							}
						}
					}
					if(policy.alternateSupplies(supplies) && run.active())
					{
						Plan prefix;
						prefix.path.push_back(origin);
						++progress.pass;
						Construction builder(field, *root, journal, progress, geometry, policy, policy.initialWidth);
						auto other = builder.build(std::move(prefix), false);
						if(solutions.submit(other.candidate, Solutions::Role::Alternative))
							working = std::move(other.candidate.path);
					}
					if(!laser && policy.effort && geometry && run.active() && journal.sync())
					{
						std::vector<Window::Bypass> choices;
						Window::Bypass::find(field, working, int(journal.required.size()), choices);
						if(!choices.empty() && run.active())
						{
							const auto &cut = *std::max_element(choices.begin(), choices.end(), [](const auto &a, const auto &b) { return a.gain < b.gain; });
							++progress.pass;
							field.trialIce = true;
							Construction builder(field, *root, journal, progress, geometry, policy, policy.initialWidth);
							auto candidate = builder.bypass(working, cut);
							solutions.submit(candidate, Solutions::Role::Alternative);
						}
					}
				}
				run.preview = {};
				run.visual = {};
				run.service = {};
				if(run.obsolete() || (policy.live && (run.cancelled() || !solutions.compatible())))
					return false;
				solutions.show();
				result = solutions.take();
				m_Context.GoalIdx = result.reachedFinish ? 0 : -1;
				return result.reachedFinish;
			}
		};
	}
}

bool CBotNet::PfRunRacelineSearch(PfAStarRunContext &Context, PfChunkResult &Result)
{
	Result = {};
	Context.GoalIdx = -1;
	if(Context.ExactGoal || !Context.m_vParticipants.empty() || !Context.pBaseWorld || Context.LocalID < 0 || Context.LocalID >= MAX_CLIENTS ||
		(Context.pCancel && Context.pCancel->load(std::memory_order_relaxed)) ||
		(Context.pRebuildPending && Context.pRebuildPending->load(std::memory_order_relaxed)))
		return false;
	const Raceline::StatsSink stats = [&](SPfUiStats &info, const PfChunkResult &route) {
		info.MemoryBytes += PfInfoResultBytes(route);
		info.RawMemoryBytes = info.MemoryBytes;
		Context.pOwner->PfInfoPublish(Context.LivePrefix, info);
	};
	return Raceline::Planner(Context, stats).execute(Result);
}
