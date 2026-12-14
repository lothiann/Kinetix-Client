#ifndef GAME_CLIENT_COMPONENTS_KINETIX_PATHFINDER_PATHFINDER_DDRACE_H
#define GAME_CLIENT_COMPONENTS_KINETIX_PATHFINDER_PATHFINDER_DDRACE_H

// Implementation included by pathfinder_astar.cpp after the shared movement primitives.
#include <game/client/prediction/entities/pickup.h>
#include <game/client/prediction/entities/projectile.h>

#include <deque>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <queue>
#include <unordered_set>

namespace PfDDrace
{
	using Context = CBotNet::PfAStarRunContext;
	using Input = CNetObj_PlayerInput;
	using Pair = std::array<Input, 2>;
	using Path = std::vector<Pair>;
	using Clock = std::chrono::steady_clock;
	constexpr int MaxPlayers = 6;
	using Commands = std::array<Input, MaxPlayers>;

	inline double timeSince(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }

	// Participants are in connection-slot order. Direct and predicted inputs use
	// ascending client ids. World.Tick retains the captured strong/weak order.
	struct RunContext
	{
		Context &context;
		const int count;
		const int tick;
		const int budget;
		std::array<int, MaxPlayers> order{};
		std::array<int, 2> pair{0, 1};
		bool requireStart = false;
		std::atomic<bool> failed{false};
		int expanded = 0;
		uint64_t nodes = 0;
		Clock::time_point began = Clock::now(), last = began;
		double idle = 0;
		bool stopped = false;
		explicit RunContext(Context &ctx) : context(ctx), count(int(ctx.m_vParticipants.size())), tick(ctx.pBaseWorld->GameTick()), budget(ctx.NodeBudget > 0 ? ctx.NodeBudget : 10000000)
		{
			std::iota(order.begin(), order.end(), 0);
			std::sort(order.begin(), order.begin() + count, [&](int a, int b) { return cid(a) < cid(b); });
		}
		int cid(int participant) const { return context.m_vParticipants[participant].m_ClientId; }
		bool cancelled() const { return failed.load(std::memory_order_relaxed) || PfOrdinary::Cancelled(context); }
		double seconds() const { return timeSince(began) - idle; }
		double limit() const { return 95.0 + 15.0 * std::clamp(context.Effort - 1, 0, 4); }
		// Only the coordinator updates the budget, after workers have completed a batch.
		bool stop(int local = 0)
		{
			if(stopped || cancelled() || expanded + local >= budget || seconds() >= limit())
				return stopped = true;
			const int perf = std::clamp(context.Performance, 1, 100);
			if(perf < 100)
			{
				const double work = timeSince(last);
				if(work >= .004)
				{
					auto start = Clock::now();
					while(timeSince(start) < work * (100 - perf) / perf && !cancelled())
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					idle += timeSince(start);
					last = Clock::now();
				}
			}
			return false;
		}
	};

	namespace Duo
	{
		using PfDDrace::Clock;
		using PfDDrace::Input;
		using PfDDrace::Pair;
		using PfDDrace::Path;
		struct World : CGameWorld
		{
			RunContext *run = nullptr;
			bool invalid = false;
			int cid(int i) const { return run->cid(run->pair[i]); }
			int offset() const { return GameTick() - run->tick; }
			CCharacter *actor(int i) { return GetCharacterById(cid(i)); }
			bool restore(const World &src)
			{
				run = src.run;
				invalid = src.invalid;
				if(RestoreWorldForSimulation(src))
					return true;
				run->failed = true;
				invalid = true;
				return false;
			}
		};
		using Ptr = std::shared_ptr<World>;
		inline CCharacter *tee(World &w, int i) { return w.actor(i); }
		inline const CCharacterCore &core(World &w, int i) { return *tee(w, i)->Core(); }
		inline vec2 pos(World &w, int i) { return core(w, i).m_Pos; }
		inline vec2 vel(World &w, int i) { return core(w, i).m_Vel; }
		inline Ptr copy(const World &src)
		{
			auto w = std::make_shared<World>();
			w->restore(src);
			return w;
		}
		inline void reset(World &dest, const World &src) { dest.restore(src); }
		inline int cycle(int prev, bool down) { return (prev + ((prev & 1) != int(down))) & 63; }
		inline Input neutral(const Input &prev)
		{
			Input v{};
			v.m_TargetY = -1;
			v.m_PlayerFlags = PLAYERFLAG_PLAYING;
			v.m_Fire = cycle(prev.m_Fire, false);
			v.m_PrevWeapon = cycle(prev.m_PrevWeapon, false);
			v.m_NextWeapon = cycle(prev.m_NextWeapon, false);
			return v;
		}
		inline Pair neutral(World &w) { return {neutral(tee(w, 0)->GetLatestInput()), neutral(tee(w, 1)->GetLatestInput())}; }
		inline bool allowed(World &w, CCharacter *ch)
		{
			if(!ch)
				return false;
			auto p = ch->Core()->m_Pos;
			if(!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(ch->Core()->m_Vel.x) || !std::isfinite(ch->Core()->m_Vel.y) || ch->GameLayerClipped(p))
				return false;
			const auto &ctx = w.run->context;
			const auto &map = *w.Collision();
			if(PfLineTouchesForbidden(ctx.pForbiddenGrid, map.GetWidth(), map.GetHeight(), ch->m_PrevPos, p))
				return false;
			if(ch->Core()->m_Super || ch->Core()->m_Invincible)
				return true;
			constexpr float radius = CCharacterCore::PhysicalSize() / 3.f;
			for(float dx : {-radius, radius})
				for(float dy : {-radius, radius})
				{
					if(map.GetCollisionAt(p.x + dx, p.y + dy) == TILE_DEATH || map.GetFrontCollisionAt(p.x + dx, p.y + dy) == TILE_DEATH)
						return false;
				}
			return true;
		}
		inline Commands expand(World &w, const Pair &p)
		{
			Commands all{};
			const auto &job = *w.run;
			for(int n = 0; n < job.count; ++n)
			{
				if(n == job.pair[0])
					all[n] = p[0];
				else if(n == job.pair[1])
					all[n] = p[1];
				else
					all[n] = neutral(w.GetCharacterById(job.cid(n))->GetLatestInput());
			}
			return all;
		}
		inline void tickAll(World &w, const Commands &all)
		{
			const auto &job = *w.run;
			for(int i = 0; i < job.count; ++i)
			{
				int n = job.order[i];
				w.GetCharacterById(job.cid(n))->OnDirectInput(&all[n]);
			}
			++w.m_GameTick;
			for(int i = 0; i < job.count; ++i)
			{
				int n = job.order[i];
				w.GetCharacterById(job.cid(n))->OnPredictedInput(&all[n]);
			}
			w.Tick();
			for(int n = 0; n < job.count; ++n)
				if(!allowed(w, w.GetCharacterById(job.cid(n))))
					w.invalid = true;
		}
		inline void applyTick(World &w, const Pair &v) { tickAll(w, expand(w, v)); }
		inline void play(World &w, const Path &path, int a = 0, int b = 200000000)
		{
			for(int k = a; k < std::min(b, (int)path.size()); ++k)
				applyTick(w, path[k]);
		}

		// Clock offsets refer to the tile phase immediately before the next movement.
		// Painted goals are independent of the map's real race timer.
		inline void phase(World &w, CCharacter &ch, int &start, int &finish, int &real)
		{
			const auto &map = *w.Collision();
			vec2 p = ch.Core()->m_Pos;
			const int tick = w.offset() + 1;
			bool valid = false, begin = false, end = false;
			auto contact = [&](int index) {
				if(index < 0)
					return;
				valid = true;
				int g = map.GetTileIndex(index), f = map.GetFrontTileIndex(index);
				begin |= g == TILE_START || f == TILE_START;
				end |= g == TILE_FINISH || f == TILE_FINISH;
			};
			int indices[64];
			int count = map.GetMapIndicesBuf(ch.m_PrevPos, p, indices, 64);
			if(count < 0)
			{
				for(int index : map.GetMapIndices(ch.m_PrevPos, p))
					contact(index);
			}
			else if(!count)
				contact(map.GetMapIndex(p));
			else
				for(int k = 0; k < count; ++k)
					contact(indices[k]);
			constexpr float s = CCharacterCore::PhysicalSize() / 3.f;
			if(valid)
				for(float dx : {-s, s})
					for(float dy : {-s, s})
						contact(map.GetPureMapIndex(p + vec2(dx, dy)));
			const auto &ctx = w.run->context;
			if(begin)
			{
				start = tick;
				real = -1;
				if(!ctx.pCustomFinishGrid && !ctx.TargetValid)
					finish = -1;
			}
			if(end && start > 0 && tick > start && real < 0)
				real = tick;
			if(ctx.TargetValid)
				end = distance(p, ctx.TargetPoint) <= ctx.GoalRadius;
			else if(ctx.pCustomFinishGrid)
				end = PfLineTouchesForbidden(ctx.pCustomFinishGrid, map.GetWidth(), map.GetHeight(), ch.m_PrevPos, p);
			else if(w.run->requireStart)
				end = real > 0;
			if(end && finish < 0)
				finish = tick;
		}
		struct Times
		{
			int start[2] = {-1, -1}, finish[2] = {-1, -1}, real[2] = {-1, -1};
			bool both() const { return finish[0] > 0 && finish[1] > 0; }
			void phase(World &w, int)
			{
				for(int i : {0, 1})
					Duo::phase(w, *tee(w, i), start[i], finish[i], real[i]);
			}
		};
	}

	namespace Duo
	{
		inline void aim(Input &v, vec2 d)
		{
			v.m_TargetX = round_to_int(d.x);
			v.m_TargetY = round_to_int(d.y);
			if(!v.m_TargetX && !v.m_TargetY)
				v.m_TargetY = -1;
		}
		inline bool press(const Input &a, const Input &b) { return ((b.m_Fire - a.m_Fire) & 63) > (a.m_Fire & 1); }
		inline int mask(World &w, int i)
		{
			int m = 0;
			for(int a = 0; a < NUM_WEAPONS; a++)
				if(tee(w, i)->GetWeaponGot(a))
					m |= 1 << a;
			return m;
		}
		inline bool switchTo(World &w, int i, int desired, Input &v)
		{
			const int current = core(w, i).m_ActiveWeapon;
			if(current == desired || desired < 0)
				return true;
			int m = mask(w, i);
			if(!(m & (1 << desired)))
				return false;
			int n = 0;
			for(int a = current; a != desired;)
			{
				a = (a + 1) % NUM_WEAPONS;
				n += ((m >> a) & 1);
			}
			v.m_NextWeapon = (v.m_NextWeapon + n * 2) & 63;
			return true;
		}

	}

	namespace Duo
	{
		// Only generate directions. Every candidate still goes through the native game tick.
		inline bool visibleHook(World &world, int actor, vec2 target, vec2 &ray, int resolution = 16)
		{
			const auto &player = core(world, actor);
			auto from = player.m_Pos;
			vec2 delta = target - from;
			float radius = CCharacterCore::PhysicalSize() + 2.f;
			if(length(delta) < .01f || length(delta) > (float)player.m_Tuning.m_HookLength + radius)
				return false;
			float angle = std::atan2(delta.y, delta.x), span = std::asin(std::min(1.f, radius / length(delta)));
			for(int n = 0; n <= resolution * 2; n++)
			{
				float a = angle + span * (((n + 1) / 2) * (n % 2 ? -1.f : 1.f) / resolution);
				vec2 d = n ? vec2(std::round(400 * std::cos(a)), std::round(400 * std::sin(a))) : delta;
				vec2 unit = normalize(d);
				auto s = from + unit * CCharacterCore::PhysicalSize() * 1.5f;
				vec2 hit, nearest;
				int tele;
				auto end = s + unit * std::min((float)player.m_Tuning.m_HookLength - 42.f, std::max(0.f, length(delta) - 42.f + 1.f));
				if(length(delta) < 42.f)
					end = s + unit * 1.f;
				world.Collision()->IntersectLineTeleHook(s, end, &hit, nullptr, &tele);
				if(closest_point_on_line(s, hit, target, nearest) && distance(nearest, target) < radius)
				{
					ray = d;
					return true;
				}
			}
			return false;
		}
	}

	namespace Route
	{
		using namespace Duo;

		constexpr float INF = 1e15f;
		struct Metric
		{
			float d = INF;
			vec2 flow{};
			float turn = 0;
			bool tight = false;
		};
		struct Field
		{
			int w, h;
			std::vector<float> dist;
			std::vector<uint8_t> wall, ice, tele, thaw, edge;
			std::vector<int> step;
			bool inside(int x, int y) const { return x >= 0 && x < w && y >= 0 && y < h; }
			int at(vec2 p) const { return std::clamp(round_to_int(p.x) / 32, 0, w - 1) + w * std::clamp(round_to_int(p.y) / 32, 0, h - 1); }
			vec2 center(int j) const { return vec2(j % w * 32 + 16, j / w * 32 + 16); }
			Field(CCollision &c, RunContext &job) : w(c.GetWidth()), h(c.GetHeight()), dist(w * h, INF), wall(w * h), ice(w * h), tele(w * h), thaw(w * h), edge(w * h), step(w * h, -1)
			{
				using Item = std::pair<float, int>;
				std::priority_queue<Item, std::vector<Item>, std::greater<Item>> q;
				std::unordered_map<int, std::vector<int>> backwards;
				for(int j = 0; j < w * h; ++j)
				{
					for(int t : {c.GetTileIndex(j), c.GetFrontTileIndex(j)})
					{
						wall[j] |= (t == TILE_SOLID || t == TILE_NOHOOK || t == TILE_DEATH);
						ice[j] |= (t == TILE_FREEZE || t == TILE_DFREEZE);
						thaw[j] |= (t == TILE_UNFREEZE);
						if(t == TILE_START)
							job.requireStart = true;
					}
					const auto &ctx = job.context;
					if(ctx.pForbiddenGrid && ctx.pForbiddenGrid[j])
						wall[j] = 1;
					if(wall[j])
						continue;
					if(ctx.TargetValid ? at(ctx.TargetPoint) == j : ctx.pCustomFinishGrid ? ctx.pCustomFinishGrid[j] != 0 :
														c.GetTileIndex(j) == TILE_FINISH || c.GetFrontTileIndex(j) == TILE_FINISH)
					{
						dist[j] = 0;
						q.emplace(0, j);
					}
					int nr = std::max(c.IsEvilTeleport(j), c.IsTeleport(j));
					if(nr)
					{
						tele[j] = 1;
						for(auto p : c.TeleOuts(nr - 1))
							backwards[at(p)].push_back(j);
					}
				}
				while(!q.empty())
				{
					if(job.cancelled())
						return;
					auto [g, k] = q.top();
					q.pop();
					if(g > dist[k])
						continue;
					auto relax = [&](int j, float cost) {if(g+cost<dist[j]){dist[j]=g+cost;step[j]=k;q.emplace(dist[j],j);} };
					if(auto it = backwards.find(k); it != backwards.end())
						for(int j : it->second)
							relax(j, 12.f);
					for(int dx = -1; dx <= 1; dx++)
						for(int dy = -1; dy <= 1; dy++)
						{
							if((!dx && !dy) || !inside(k % w + dx, k / w + dy))
								continue;
							const int j = k + dx + dy * w;
							if(wall[j] || tele[j])
								continue;
							if(dx && dy && (wall[k + dx] || wall[k + dy * w] || tele[k + dx] || tele[k + dy * w]))
								continue;
							const float freeze = (!ice[j] && ice[k] ? 130.f : 0.f) + (ice[k] ? 8.f : 0.f);
							relax(j, (dx && dy ? 45.254834f : 32.f) + freeze);
						}
				}
				for(int k = 0; k < w * h; k++)
					if(!wall[k])
					{
						int blocked = 0;
						for(int n : {-1, 1, -w, w})
							if(k + n >= 0 && k + n < w * h)
							{
								int j = k + n;
								bool trap = tele[j] && dist[j] > dist[k] + 60;
								if(trap)
									edge[k] |= 2;
								blocked += wall[j] || ice[j] || trap;
							}
						if(blocked >= 2)
							edge[k] |= 1;
					}
			}
			Metric metric(vec2 p) const
			{
				const int k = at(p);
				int j = k;
				Metric m;
				m.d = dist[k];
				m.tight = edge[k] != 0;
				if(m.d > INF * .5f || step[k] < 0)
					return m;
				vec2 last{};
				for(int i = 0; i < 5 && !tele[j] && step[j] >= 0; i++)
				{
					int next = step[j];
					vec2 axis = normalize(center(next) - center(j));
					if(i > 0 && dot(axis, last) < .6f)
					{
						m.turn = distance(center(j), p);
						if(m.turn >= 26)
							break;
					}
					last = axis;
					j = next;
					if(i == 0)
						m.d = dist[k] + distance(p, center(j)) - distance(center(j), center(k));
					if(i == 1 && edge[j] & 2)
						m.tight = true;
					if(distance(center(j), p) >= (m.tight ? 52.f : 98.f))
						break;
				}
				vec2 d = center(j) - p;
				m.flow = length(d) > .01f ? normalize(d) : last;
				return m;
			}
		};
	}

	namespace Route
	{
		using PfOrdinary::SKey;
		using PfOrdinary::SKeyHash;
		using PfOrdinary::SMotion;
		struct Stat
		{
			RunContext &job;
			double start = job.seconds();
			int exp = 0, tele = 0, catchCount = 0, shots = 0, switches = 0, frozen = 0;
			long long sim = 0;
			double sec() const { return job.stop(exp) ? 1.e12 : job.seconds() - start; }
		};
		SMotion capture(World &w, int i)
		{
			SMotion s;
			auto *ch = tee(w, i);
			auto &c = *ch->Core();
			c.Write(&s.m_Net);
			s.m_Prev = ch->m_PrevPos;
			s.m_JumpedTotal = c.m_JumpedTotal;
			s.m_Tick = w.offset();
			return s;
		}
		struct Node
		{
			Ptr world;
			int t = 0, record = 0;
			float rank = 0;
			uint64_t key = 0;
			bool operator<(const Node &b) const { return rank != b.rank ? rank < b.rank : record < b.record; }
		};
		struct Edge
		{
			int parent, t, hold;
			Input in;
		};
		struct Leg
		{
			Path path;
			bool success = false;
			float d = INF;
			int actor = -1;
		};
		uint64_t label(World &w, int i, const Metric &m)
		{
			auto s = capture(w, i);
			auto k = PfOrdinary::Key(s);
			auto &c = core(w, i);
			if(m.tight)
			{
				k.m_a[0] = s.m_Net.m_X / 3;
				k.m_a[1] = s.m_Net.m_Y / 3;
				k.m_a[2] = s.m_Net.m_VelX / 256;
				k.m_a[3] = s.m_Net.m_VelY / 256;
			}
			if(c.HookedPlayer() >= 0)
				k.m_a[11] = 1 + c.m_HookTick / 4;
			if(c.m_HookState == HOOK_GRABBED && c.HookedPlayer() == -1 && distance(c.m_Pos, c.m_HookPos) < 35)
			{
				k.m_a[7] /= 2;
				k.m_a[8] /= 2;
			}
			k.m_a[12] = tee(w, i)->m_FreezeTime / 4 + 64 * (c.HookedPlayer() == w.cid(1 - i) ? 2 - i : 0) + 192 * std::min(10, tee(w, i)->GetReloadTimer()) + 4096 * c.m_ActiveWeapon;
			return SKeyHash{}(k);
		}
		uint64_t combined(World &w, int i, const Field &field, bool coupled)
		{
			uint64_t k = label(w, i, field.metric(pos(w, i)));
			if(coupled || distance(pos(w, 0), pos(w, 1)) < 400)
			{
				uint64_t l = label(w, 1 - i, field.metric(pos(w, 1 - i)));
				k ^= l + 0x9e3779b97f4a7c15ULL + (k << 6) + (k >> 2);
			}
			return k;
		}
		bool available(World &w, int i) { return !tee(w, i)->m_FreezeTime && !core(w, i).m_DeepFrozen; }
		bool free(World &w, int i, const Field &field) { return available(w, i) && !field.ice[field.at(pos(w, i))]; }
		void support(World &w, int i, std::vector<Input> &out, bool approach)
		{
			auto &a = core(w, i);
			auto &b = core(w, 1 - i);
			auto d = b.m_Pos - a.m_Pos;
			float sep = length(d);
			if(sep > 411 || a.m_Solo || b.m_Solo || !w.Teams()->CanCollide(w.cid(i), w.cid(1 - i)))
				return;
			bool jump = !(a.m_Jumped & 1) && (!(a.m_Jumped & 2) || tee(w, i)->IsGrounded());
			auto base = neutral(tee(w, i)->GetLatestInput());
			vec2 ray;
			bool visible = !a.m_HookHitDisabled && a.m_HookState == HOOK_IDLE && [&] {
				if(!approach)
					return visibleHook(w, i, b.m_Pos, ray, 5);
				ray = d;
				vec2 hit;
				return sep >= .01f && (!w.Collision()->IntersectLine(a.m_Pos, b.m_Pos, &hit, nullptr) || distance(hit, b.m_Pos) < CCharacterCore::PhysicalSize());
			}();
			auto point = [&](Input &v, vec2 dir) { aim(v, approach && length(dir) > .001f ? normalize(dir) * 1000.f : dir); };
			bool canHit = sep < 63.0f && !a.m_HammerHitDisabled && tee(w, i)->GetReloadTimer() == 0;
			for(int dir : {-1, 0, 1})
				for(int j = 0; j <= int(jump); j++)
				{
					auto v = base;
					v.m_Direction = dir;
					v.m_Jump = j;
					if(visible)
					{
						point(v, ray);
						v.m_Hook = 1;
						out.push_back(v);
					}
					if(canHit && switchTo(w, i, WEAPON_HAMMER, v))
					{
						v.m_Hook = 0;
						point(v, d);
						v.m_Fire = cycle(v.m_Fire, true);
						out.push_back(v);
						if(a.m_HookState == HOOK_GRABBED || visible)
						{
							v.m_Hook = 1;
							out.push_back(v);
						}
					}
				}
		}
		std::vector<Input> choices(World &w, int i, const Field &field, int detail, bool approach)
		{
			const auto &p = core(w, i);
			auto m = field.metric(p.m_Pos);
			Input base = neutral(tee(w, i)->GetLatestInput());
			if(approach)
				base.m_TargetY = -1000;
			if(!available(w, i))
				return {base};
			auto all = PfOrdinary::Actions(capture(w, i), *w.Collision());
			std::vector<Input> result;
			result.reserve(all.size() + 24);
			int dir = (m.flow.x > .25f) - (m.flow.x < -.25f);
			for(const auto &a : all)
			{
				if(a.m_Hook && p.m_HookState == HOOK_IDLE && detail < 2)
				{
					if(a.m_Direction != dir && a.m_Direction != ((p.m_Vel.x < 0) - (p.m_Vel.x > 0)))
						continue;
					if(a.m_Jump && a.m_Direction != dir)
						continue;
					if(!detail && a.m_Direction != dir)
						continue;
				}
				result.push_back(a.Input(base));
			}
			support(w, i, result, approach);
			return result;
		}
		bool change(const CNetObj_CharacterCore &a, const CCharacterCore &b)
		{
			return (a.m_HookState == HOOK_FLYING && b.m_HookState == HOOK_GRABBED) ||
			       (a.m_HookState == HOOK_GRABBED && b.m_HookState == HOOK_GRABBED && ((a.m_HookX < a.m_X) != (b.m_HookPos.x < b.m_Pos.x))) ||
			       (a.m_HookState != HOOK_IDLE && b.m_HookState == HOOK_IDLE) || a.m_Jumped != b.m_Jumped || a.m_HookedPlayer != b.HookedPlayer();
		}
		struct Engine
		{
			const Field &f;
			Stat &st;
			double deadline;
			int detail = 0;
			bool verbose = false;
			bool approach = false;
			float score(World &w, int i, Metric m) const
			{
				vec2 v = vel(w, i), p = pos(w, i);
				float projection = dot(m.flow, v);
				float lead = m.tight ? 2.8f : 6.5f;
				if(m.turn > 0)
					lead = std::min(lead, 1.8f + .055f * m.turn);
				float value = m.d - lead * projection;
				if(m.tight)
				{
					vec2 ahead = p + v * 3.5f;
					int index = f.at(ahead);
					if(f.tele[index] && f.dist[index] > m.d + 64)
						value += 40.f;
					if(f.wall[index] && projection < 1.f)
						value += 4.f;
				}
				if(!free(w, i, f))
				{
					auto &o = core(w, 1 - i);
					float d = distance(o.m_Pos, p);
					bool help = available(w, 1 - i) && (d < 180 || o.HookedPlayer() == w.cid(i));
					float penalty = (help ? 105.f : 205.f) - std::clamp(projection * 4.f, 0.f, 64.f);
					value += penalty;
				}
				return value;
			}
			Input partner(World &w, int i, const Path &schedule, int t) const
			{
				if(t < (int)schedule.size())
					return schedule[t][i];
				auto v = neutral(tee(w, i)->GetLatestInput());
				if(approach)
					v.m_TargetY = -1000;
				return v;
			}
			Leg plan(World &origin, int i, const Path &schedule, float goal, float backup, int limit)
			{
				int o = 1 - i;
				bool both = !schedule.empty();
				std::multiset<Node> q;
				std::unordered_map<uint64_t, int> visited;
				std::vector<Edge> edges(1);
				edges.reserve(65536);
				World work;
				Node start{copy(origin)};
				start.key = combined(origin, i, f, both);
				q.insert(start);
				visited[start.key] = 0;
				int last = 0;
				float rootD = f.metric(pos(origin, i)).d;
				float record = rootD;
				int begin = st.exp;
				auto make = [&](int k, bool found) {
					Leg l;
					l.actor = i;
					l.success = found;
					l.d = record;
					l.path.resize(edges[k].t);
					for(int j = k; j; j = edges[j].parent)
					{
						auto &e = edges[j];
						for(int t = e.t - e.hold; t < e.t; t++)
							l.path[t][i] = e.in;
					}
					reset(work, origin);
					for(int t = 0; t < (int)l.path.size(); t++)
					{
						l.path[t][o] = partner(work, o, schedule, t);
						applyTick(work, l.path[t]);
					}

					return l;
				};
				bool ready = free(origin, i, f) && rootD <= goal;
				if(ready && (!both || (free(origin, o, f) && f.metric(pos(origin, o)).d <= backup)))
					return make(0, true);
				while(!q.empty() && st.exp - begin < limit && st.sec() < deadline)
				{
					auto n = *q.begin();
					q.erase(q.begin());
					auto checkKey = visited.find(n.key);
					if(checkKey != visited.end() && checkKey->second < n.t)
						continue;
					++st.exp;
					auto actions = choices(*n.world, i, f, detail, approach);
					const float base = f.metric(pos(*n.world, i)).d;
					for(const auto &v : actions)
					{
						reset(work, *n.world);
						int hold = 0;
						bool win = false, bad = false;
						Metric m;
						for(; hold < 200;)
						{
							auto old = capture(work, i);
							auto prev = pos(work, i);
							bool wasFrozen = !available(work, i);
							Pair p;
							p[i] = v;
							p[o] = partner(work, o, schedule, n.t + hold);
							applyTick(work, p);
							++st.sim;
							++hold;
							auto &c = core(work, i);
							if(!std::isfinite(c.m_Pos.x) || !std::isfinite(c.m_Pos.y))
							{
								bad = true;
								break;
							}
							if(work.invalid || (approach && (!free(work, i, f) || (both && !free(work, o, f)))))
							{
								bad = true;
								break;
							}
							m = f.metric(c.m_Pos);
							const int index = f.at(c.m_Pos);
							if(m.d > INF * .5f || ((f.tele[index] || distance(prev, c.m_Pos) > 80) && m.d > base + 90))
							{
								++st.tele;
								bad = true;
								break;
							}
							st.catchCount += (c.HookedPlayer() == work.cid(o));
							st.shots += press(tee(*n.world, i)->GetLatestInput(), v) && hold == 1;
							if(!available(work, i))
							{
								++st.frozen;
								if(hold > 10 && f.ice[index] && length(c.m_Vel) < .55f && tee(work, i)->IsGrounded())
								{
									bad = true;
									break;
								}
								continue;
							}
							bool own = m.d <= goal && free(work, i, f);
							if(own && (!both || (free(work, o, f) && f.metric(pos(work, o)).d <= backup)))
							{
								win = true;
								break;
							}
							if(wasFrozen || hold >= 5 || change(old.m_Net, c) ||
								(hold > 1 && ((old.m_Net.m_VelX && !c.m_Vel.x) || (old.m_Net.m_VelY && !c.m_Vel.y))) ||
								((v.m_Fire & 1) != 0))
								break;
						}
						if(bad || !available(work, i))
							continue;
						int t = n.t + hold;
						if(win)
						{
							edges.push_back({n.record, t, hold, v});
							record = m.d;
							return make((int)edges.size() - 1, true);
						}
						float d = score(work, i, m);
						if(both)
						{
							auto b = f.metric(pos(work, o));
							d += .65f * std::max(0.f, b.d - backup - std::max(0, (int)schedule.size() - t) * 13.f);
						}
						float rank = (d - rootD) + t * (detail ? 4.f : 2.7f);
						bool improved = free(work, i, f) && m.d < record;
						if(!improved && q.size() >= 512 && q.rbegin()->rank <= rank)
							continue;
						auto k = combined(work, i, f, both);
						auto it = visited.find(k);
						if(it != visited.end() && it->second <= t)
							continue;
						int id = (int)edges.size();
						edges.push_back({n.record, t, hold, v});
						if(improved)
						{
							record = m.d;
							last = id;
						}
						visited[k] = t;
						q.insert({copy(work), t, id, rank, k});
						if(q.size() > 512)
						{
							auto end = std::prev(q.end());
							auto dit = visited.find(end->key);
							if(dit != visited.end() && dit->second == end->t)
								visited.erase(dit);
							q.erase(end);
						}
					}
				}
				return make(last, false);
			}
		};
		struct Trial
		{
			Path path;
			float merit = INF, remain = INF;
		};
		float high(const Field &f, World &w) { return std::max(f.metric(pos(w, 0)).d, f.metric(pos(w, 1)).d); }
		Trial attempt(Engine &engine, World &w, int lead, float stride, int budget)
		{
			const auto &f = engine.f;
			float now = high(f, w);
			float goal = std::min(now - stride, f.metric(pos(w, lead)).d - 64.f);
			auto a = engine.plan(w, lead, {}, goal - 114.f, INF, budget);
			if(a.path.empty() || a.d >= now - 40)
				return {};
			float catchGoal = std::max(goal, a.d + 2.f);
			auto b = engine.plan(w, 1 - lead, a.path, catchGoal, catchGoal, budget);
			if(b.path.empty())
				return {};
			auto r = copy(w);
			Trial res;
			for(int t = 0; t < (int)b.path.size(); t++)
			{
				applyTick(*r, b.path[t]);
				if(!free(*r, 0, f) || !free(*r, 1, f))
					continue;
				float d = high(f, *r);
				if(d >= now - 32)
					continue;
				float merit = d + .7f * t;
				if(merit < res.merit)
				{
					res.merit = merit;
					res.remain = d;
					res.path.resize(t + 1);
				}
			}
			std::copy_n(b.path.begin(), res.path.size(), res.path.begin());
			return res;
		}
		bool same(World &w, World &b)
		{
			if(w.GameTick() != b.GameTick())
				return false;
			for(int i : {0, 1})
			{
				auto a = capture(w, i), z = capture(b, i);
				if(!PfOrdinary::SameSample({a.m_Net, a.m_JumpedTotal}, {z.m_Net, z.m_JumpedTotal}) || a.m_Prev != z.m_Prev ||
					mask(w, i) != mask(b, i) || core(w, i).m_ActiveWeapon != core(b, i).m_ActiveWeapon ||
					tee(w, i)->m_FreezeTime != tee(b, i)->m_FreezeTime || tee(w, i)->GetAttackTick() != tee(b, i)->GetAttackTick() ||
					tee(w, i)->GetReloadTimer() != tee(b, i)->GetReloadTimer())
					return false;
			}
			return true;
		}

	}

	constexpr int Cell = 32;
	constexpr int Half = CCharacterCore::PhysicalSize() / 2;
	constexpr int Stop = Half + 1; // Last integer centre without a wall collision.
	struct StartGate
	{
		int left, right, top, bottom, ceiling, drop;
	};
	struct Landmarks
	{
		StartGate gate{};
		int axis = 0;
		int corner = -1, approach = -1, shaft = -1, start = -1, ramp = -1;
		vec2 base{}, landing{}, mouth{};
	};

	// Follow the directed field from the actual spawn. Start may have multiple
	// components. Only the component crossed by this route belongs to the drop.
	Landmarks discover(const Route::Field &f, CCollision &map, vec2 spawn)
	{
		Landmarks l;
		const int w = f.w;
		auto solid = [&](int k) {
			if(k < 0 || k >= w * f.h)
				return false;
			int tile = map.GetTileIndex(k);
			return tile == TILE_SOLID || tile == TILE_NOHOOK;
		};
		auto isStart = [&](int k) {
			return map.GetTileIndex(k) == TILE_START || map.GetFrontTileIndex(k) == TILE_START;
		};
		int previous = -1;
		for(int k = f.at(spawn); k >= 0; previous = k, k = f.step[k])
		{
			if(l.start < 0 && isStart(k))
				l.start = k;
			if(l.start < 0)
				continue;
			if(f.ice[k])
			{
				// First unavoidable freeze on the best route after Start. The
				// endpoint must be a vertical one-cell opening with two shoulders.
				if(!(previous >= 0 && previous == k - w && k % w > 0 && k % w + 1 < w && solid(k - 1) && solid(k + 1)))
					return {};
				l.shaft = previous;
				l.mouth = vec2(f.center(previous).x, k / w * Cell - Stop);
				break;
			}
			if(l.corner >= 0 || previous < 0 || f.step[k] != k - w || !solid(k + w))
				continue;
			const int direction = k % w - previous % w;
			if(std::abs(direction) != 1 || !f.inside(k % w + direction, k / w) || !solid(k + direction))
				continue;
			int next = k + direction;
			while(next >= w && solid(next))
				next -= w;
			if(next < w || f.wall[next] || f.tele[next] || f.ice[next])
				continue;
			l.axis = direction;
			l.corner = k;
			l.base = vec2(f.center(k).x + direction * (Cell / 2 - Stop), (k / w + 1) * Cell - Stop);
			l.landing = vec2(f.center(next).x, (next / w + 1) * Cell - Stop);
		}
		if(!(l.start >= 0 && l.shaft >= 0 && l.corner >= 0))
			return {};
		int minX = l.start % w, maxX = minX, minY = l.start / w, maxY = minY;
		std::vector<int> queue{l.start};
		std::vector<bool> seen(w * f.h);
		seen[l.start] = true;
		for(size_t j = 0; j < queue.size(); ++j)
		{
			const int k = queue[j], x = k % w, y = k / w;
			minX = std::min(minX, x);
			maxX = std::max(maxX, x);
			minY = std::min(minY, y);
			maxY = std::max(maxY, y);
			for(int d : {-w, -1, 1, w})
			{
				const int a = k + d;
				if(a < 0 || a >= f.h * w || std::abs(a % w - x) > 1 || seen[a] || !isStart(a))
					continue;
				seen[a] = true;
				queue.push_back(a);
			}
		}
		int entry = l.axis > 0 ? minX : maxX, exit = l.axis > 0 ? maxX : minX;
		int ceiling = minY, drop = minY;
		while(ceiling > 0 && !solid((ceiling - 1) * w + entry))
			--ceiling;
		if(!(f.inside(exit + l.axis, minY)))
			return {};
		while(drop < f.h && solid(drop * w + exit + l.axis))
			++drop;
		if(!(drop < f.h && drop > maxY && ceiling < minY))
			return {};
		l.gate = {minX * Cell, (maxX + 1) * Cell, minY * Cell, (maxY + 1) * Cell, ceiling * Cell, drop * Cell + Stop};
		// The entry lip is the first support found by scanning up the adjacent
		// wall. Walk back over this continuous runway until it ends at a gap.
		int lip = minY;
		while(lip > 0 && solid(lip * w + entry - l.axis))
			--lip;
		if(!(f.inside(entry - l.axis, lip) && lip < minY))
			return {};
		int back = entry - l.axis;
		while(f.inside(back - l.axis, lip) && solid((lip + 1) * w + back - l.axis) && !f.wall[lip * w + back - l.axis])
			back -= l.axis;
		l.ramp = lip * w + back;
		// Start the kinetic beam on a supported tile within one gate width of
		// the drop. The runway extent and the gate span come from this component.
		int span = std::min(std::abs(entry - back), maxX - minX + 1);
		l.approach = lip * w + entry - l.axis * span;
		return l;
	}

	bool supported(const Route::Field &f, const Landmarks &l, CCharacter *tee)
	{
		vec2 p = tee->m_Pos;
		return f.at(p) == l.shaft && tee->IsGrounded() && p.y == l.mouth.y &&
		       tee->m_FreezeTime == 0 && !tee->Core()->m_DeepFrozen;
	}

	namespace Approach
	{
		using namespace PfOrdinary;
		using World = Duo::World;
		using Snapshot = Duo::Ptr;
		struct Race
		{ int start = -1, finish = -1, real = -1; };
		using Races = std::array<Race, 2>;
		static bool phase(World &w, Races &r)
		{
			if(w.invalid)
				return false;
			for(int i : {0, 1})
				Duo::phase(w, *w.actor(i), r[i].start, r[i].finish, r[i].real);
			return true;
		}
		static void advancePair(World &w, Pair &pair)
		{
			for(int i : {0, 1})
			{
				const auto counters = Duo::neutral(w.actor(i)->GetLatestInput());
				pair[i].m_Fire = counters.m_Fire;
				pair[i].m_NextWeapon = counters.m_NextWeapon;
				pair[i].m_PrevWeapon = counters.m_PrevWeapon;
			}
			Duo::applyTick(w, pair);
		}
		constexpr int lag = 16;
		// The coordinator consumes results in action order, irrespective of which
		// thread restored and simulated a candidate.
		class Batch
		{
			std::vector<std::thread> workers;
			std::mutex mutex;
			std::condition_variable ready, done;
			std::function<void(int, int)> task;
			std::atomic<int> next{0};
			int size = 0, remaining = 0, generation = 0;
			bool quit = false;
			void consume(int worker)
			{
				for(;;)
				{
					int i = next.fetch_add(1, std::memory_order_relaxed);
					if(i >= size)
						return;
					task(i, worker);
				}
			}
			void work(int index)
			{
				std::unique_lock<std::mutex> lock(mutex);
				int seen = 0;
				for(;;)
				{
					ready.wait(lock, [&] { return quit || seen != generation; });
					if(quit)
						return;
					seen = generation;
					lock.unlock();
					consume(index);
					lock.lock();
					if(--remaining == 0)
						done.notify_one();
				}
			}

		public:
			explicit Batch(int count)
			{
				for(int i = 1; i < count; ++i)
					workers.emplace_back(&Batch::work, this, i);
			}
			~Batch()
			{
				{
					std::lock_guard<std::mutex> lock(mutex);
					quit = true;
				}
				ready.notify_all();
				for(auto &worker : workers)
					worker.join();
			}
			size_t threads() const { return workers.size() + 1; }
			template<class Function>
			void run(int count, Function fn)
			{
				if(count < 4 || workers.empty())
				{
					for(int i = 0; i < count; ++i)
						fn(i, 0);
					return;
				}
				{
					std::lock_guard<std::mutex> lock(mutex);
					task = fn;
					size = count;
					next.store(0, std::memory_order_relaxed);
					++generation;
					remaining = int(workers.size());
				}
				ready.notify_all();
				consume(0);
				std::unique_lock<std::mutex> lock(mutex);
				done.wait(lock, [&] { return !remaining; });
				task = {};
			}
		};
		Input move(int d = 0)
		{
			Input a{};
			a.m_Direction = d;
			a.m_PlayerFlags = PLAYERFLAG_PLAYING;
			a.m_TargetY = -1000;
			return a;
		}
		SMotion capture(World &w, int cid, const Races &r)
		{
			SMotion m{};
			auto *c = w.actor(cid);
			c->Core()->Write(&m.m_Net);
			m.m_Prev = c->m_PrevPos;
			m.m_JumpedTotal = c->Core()->m_JumpedTotal;
			m.m_Tick = w.offset();
			m.m_Start = r[cid].start;
			return m;
		}
		bool match(const SMotion &a, const SMotion &b) { return SameSample({a.m_Net, a.m_JumpedTotal}, {b.m_Net, b.m_JumpedTotal}); }
		bool follows(SMotion follower, const SMotion &leader)
		{
			// Releasing a hook retains its old direction and age. The next launch
			// replaces both. Ignore only this history when comparing different tees.
			if(follower.m_Net.m_HookState == HOOK_IDLE && leader.m_Net.m_HookState == HOOK_IDLE)
			{
				follower.m_Net.m_HookTick = leader.m_Net.m_HookTick;
				follower.m_Net.m_HookDx = leader.m_Net.m_HookDx;
				follower.m_Net.m_HookDy = leader.m_Net.m_HookDy;
			}
			return match(follower, leader);
		}
		bool close(World &w)
		{
			auto *a = w.actor(0)->Core(), *b = w.actor(1)->Core();
			return a->HookedPlayer() >= 0 || b->HookedPlayer() >= 0 || distance(a->m_Pos, b->m_Pos) < 36;
		}
		struct Tail
		{
			Input in;
			SMotion expected;
			int frozen;
		};
		struct Node
		{
			Snapshot w;
			Races r;
			std::deque<Tail> tail;
			SMotion m;
			float rank = 0;
			int hist = 0;
		};
		struct Edge
		{
			int prev;
			std::vector<Pair> v;
		};
		using Owned = std::unique_ptr<World>;
		struct Worlds
		{
			std::vector<Owned> unused;
			Owned get()
			{
				if(unused.empty())
					return std::make_unique<World>();
				auto w = std::move(unused.back());
				unused.pop_back();
				return w;
			}
			void recycle(Owned w)
			{
				if(w)
					unused.emplace_back(std::move(w));
			}
		};
		struct Motion
		{
			std::array<Tail, 16> tail{};
			unsigned head = 0;
			Races r{};
			SMotion m{};
			Motion() = default;
			explicit Motion(const Node &n) : r(n.r), m(n.m)
			{
				std::copy(n.tail.begin(), n.tail.end(), tail.begin());
			}
			bool tick(World &w, const Input &a, Pair *out = nullptr)
			{
				auto &old = tail[head];
				Pair p{old.in, a};
				advancePair(w, p);
				if(out)
					*out = p;
				if(w.run->cancelled() || !phase(w, r) || close(w))
					return false;
				m = capture(w, 1, r);
				if(!follows(capture(w, 0, r), old.expected) || old.frozen != w.actor(0)->m_FreezeTime)
					return false;
				old = {a, m, w.actor(1)->m_FreezeTime};
				head = (head + 1) % tail.size();
				return true;
			}
		};
		struct Live
		{
			Owned w;
			Motion state;
			int hist = 0;
			void restore(const Live &parent)
			{
				w->restore(*parent.w);
				state = parent.state;
			}
		};
		struct Test : Live
		{
			Path edge;
			bool valid, win;
			void probe(const Live &parent, Input in, bool launch, int freezeY)
			{
				restore(parent);
				valid = false;
				win = false;
				edge.clear();
				auto &map = *w->Collision();
				for(int i = 0; i < 90; ++i)
				{
					auto old = state.m.m_Net;
					auto *c = w->actor(1);
					bool frozen = c->m_FreezeTime != 0;
					if(!state.tick(*w, frozen ? move() : in, &edge.emplace_back()))
						return;
					auto &b = state.m.m_Net;
					int tile = map.GetPureMapIndex(c->m_Pos);
					if(map.IsEvilTeleport(tile) || map.IsTeleport(tile) || distance(vec2(old.m_X, old.m_Y), c->m_Pos) > 80)
						return;
					if(launch)
					{
						if(b.m_Y <= freezeY + 31 && !c->m_FreezeTime && map.GetTileIndex(tile) == TILE_UNFREEZE)
						{
							win = true;
							break;
						}
						if(c->m_FreezeTime)
						{
							if(i == 89 || (b.m_Y > freezeY + 90 && b.m_VelY >= 0))
								return;
							continue;
						}
					}
					else
					{
						if(c->m_FreezeTime || map.GetTileIndex(tile) == TILE_FREEZE || map.GetFrontTileIndex(tile) == TILE_FREEZE)
							return;
						if(state.r[0].start >= 0 && state.r[1].start >= 0)
						{
							win = true;
							break;
						}
					}
					if(i >= 4 || frozen || (old.m_HookState == HOOK_FLYING && b.m_HookState == HOOK_GRABBED) ||
						(old.m_HookState != HOOK_IDLE && b.m_HookState == HOOK_IDLE) || old.m_Jumped != b.m_Jumped)
						break;
				}
				valid = true;
			}
		};

		struct Launch
		{
			RunContext &job;
			Worlds storage;
			vec2 Base;
			StartGate gate{};
			int width = 0, height = 0, freezeY = 0, forward = 1, expansions = 0;
			long long sims = 0;
			Snapshot snapshot(World &src)
			{
				auto w = storage.get();
				w->restore(src);
				return Snapshot(w.release(), [this](World *p) { storage.recycle(Owned(p)); });
			}
			bool sync(World &root, Node &start, Path &path)
			{
				World w;
				if(!w.restore(root))
					return false;
				while(!w.Collision()->IsOnGround(w.actor(0)->m_Pos, 28) && path.size() < 40)
				{
					Pair p{move(), move()};
					advancePair(w, p);
					path.push_back(p);
				}
				auto floor = snapshot(w);
				constexpr int runup = 8;
				std::vector<int> directions(runup, forward);
				for(int d : directions)
				{
					Pair p{move(), move(d)};
					advancePair(w, p);
				}
				SMotion desired = capture(w, 1, start.r);
				// A grounded tee can be a few pixels off its spawn column. Recover
				// the same takeoff phase with real movement, never by moving the root.
				const vec2 origin = Duo::pos(*floor, 1);
				const int offset = int(origin.x) / Cell * Cell + Cell / 2 - round_to_int(origin.x);
				if(offset && floor->actor(1)->IsGrounded() && std::abs(Duo::vel(*floor, 1).x) < .01f)
				{
					const vec2 target = Position(desired) + vec2(offset, 0);
					bool aligned = false;
					for(int extra = 0; extra <= 4 && !aligned; ++extra)
						for(int pattern = 0; pattern < 243 && !aligned; ++pattern)
						{
							if(job.stop() || !w.restore(*floor))
								return false;
							int code = pattern;
							std::vector<int> candidate(runup + extra, forward);
							for(int i = 0; i < 5; ++i, code /= 3)
								candidate[i] = forward * (1 - code % 3);
							for(int d : candidate)
							{
								Pair p{move(), move(d)};
								advancePair(w, p);
								++sims;
								if(w.invalid || close(w))
									break;
							}
							if(!w.invalid && !close(w) && Duo::pos(w, 1) == target && Duo::vel(w, 1) == Velocity(desired))
							{
								directions = std::move(candidate);
								desired = capture(w, 1, start.r);
								aligned = true;
							}
						}
				}
				const int count = int(directions.size());
				for(int wait = 0; wait < lag + count; wait++)
					for(int taps = 0; taps < 8; taps++)
						for(int pattern = 0; pattern < (1 << taps); pattern++)
						{
							if(wait + taps > lag + count)
								continue;
							if(!w.restore(*floor) || job.stop())
								return false;
							Path extra;
							std::deque<Tail> tail;
							bool good = true;
							for(int i = 0; i < lag + count; i++)
							{
								Pair p{move(forward * (i < wait ? 0 : i < wait + taps ? ((pattern >> (i - wait)) & 1) :
															1)),
									move(i < count ? directions[i] : forward)};
								advancePair(w, p);
								++sims;
								extra.push_back(p);
								if(w.invalid || close(w))
								{
									good = false;
									break;
								}
								if(i >= count)
									tail.push_back({p[1], capture(w, 1, start.r), 0});
							}
							if(good && follows(capture(w, 0, start.r), desired))
							{
								path.insert(path.end(), extra.begin(), extra.end());
								start.tail = tail;
								start.w = snapshot(w);
								start.m = capture(w, 1, start.r);
								return true;
							}
						}
				return false;
			}
			bool base(const SMotion &s) { return Position(s) == Base && s.m_Net.m_VelX == 0 && s.m_Net.m_VelY == 0; }

			struct KEdge
			{
				int parent;
				Input a;
				int hold;
			};
			float score(const SMotion &s, int mode, float boost)
			{
				vec2 p = Position(s), v = Velocity(s);
				float x = forward * p.x, y = p.y, vx = forward * v.x, vy = v.y;
				if(mode && x < gate.right && y < gate.drop)
				{
					float top = gate.ceiling + 16, excess = std::max(0.f, y - top - std::min(vy, 0.f) * std::min(vy, 0.f));
					float fall = std::sqrt(std::max(0.f, vy * vy + gate.drop - y));
					float ticks = (fall - vy) * 2;
					float miss = std::abs(x + ticks * std::clamp(vx, 6.f, 15.f) - (gate.right - 38));
					return -(fall * 40 + vx * 7 - miss * .39f - excess * (vy < 0 ? .16f : 0) - std::max(0.f, x - gate.right + 30) * 3 + x * .07f);
				}
				float energy = std::sqrt(std::max(0.f, vx * vx + vy * vy * .55f + .45f * (Base.y - y)));
				float speed = vx * .75f + energy * .25f;
				float projected = x + boost * speed;
				float remain = forward * Base.x - x;
				if(remain < 320)
					projected = x + std::min(boost, remain / 20) * speed * .5f - (Base.y - y) * .25f;
				return -projected;
			}
			std::vector<Input> choices(const SMotion &s, const CCollision &map, int turn)
			{
				std::vector<Input> out;
				auto p = Position(s);
				auto v = Velocity(s);
				bool pre = forward * p.x < gate.right - 16 && p.y < gate.drop;
				bool held = s.m_Net.m_HookState != HOOK_IDLE;
				for(auto &a : Actions(s, map))
				{
					if(a.m_Direction != forward)
					{
						if(!pre || a.m_Hook || a.m_Jump)
							continue;
					}
					if(a.m_Hook && !held)
					{
						if(forward * a.m_X < -350 || a.m_Y > 300)
							continue;
						if(a.m_Jump)
							continue;
						if(pre && v.y > 3 && p.y < gate.bottom - 40)
							continue;
					}
					out.push_back(a.Input({}));
				}
				return out;
			}
			// One parent at a time. Native evaluation is independent, while queue insertion,
			// key eviction, first goal and reconstruction all use the original action order.
			bool solveBatch(Batch &pool, Live &start, Path &path, const CGuide &guide, bool launch, int cap, float weight, float momentum)
			{
				std::map<std::pair<float, int>, Live> open;
				std::unordered_map<SKey, int, SKeyHash> closed;
				std::vector<Edge> history(1);
				std::vector<Test> tests;
				std::vector<Input> actions;
				float best = guide.Distance(Position(start.state.m));
				open.emplace(std::make_pair(0.f, 0), std::move(start));
				while(!open.empty() && expansions < 100000 && !job.stop(expansions))
				{
					Live parent = std::move(open.begin()->second);
					open.erase(open.begin());
					const auto &m = parent.state.m;
					auto it = closed.find(Key(m));
					if(it != closed.end() && it->second < m.m_Tick)
					{
						storage.recycle(std::move(parent.w));
						continue;
					}
					++expansions;
					actions.clear();
					for(auto &a : Actions(m, *parent.w->Collision()))
					{
						if(a.m_Hook && m.m_Net.m_HookState == HOOK_IDLE && a.m_Y > 350 && a.m_Direction != forward)
							continue;
						if(a.m_Jump && a.m_Hook && m.m_Net.m_HookState == HOOK_IDLE && a.m_Direction == 0)
							continue;
						actions.push_back(a.Input({}));
					}
					if(tests.size() < actions.size())
						tests.resize(actions.size());
					for(size_t j = 0; j < actions.size(); ++j)
						if(!tests[j].w)
							tests[j].w = storage.get();
					pool.run(int(actions.size()), [&](int j, int) { tests[j].probe(parent, actions[j], launch, freezeY); });
					for(size_t j = 0; j < actions.size(); ++j)
						sims += tests[j].edge.size();
					for(size_t j = 0; j < actions.size(); ++j)
					{
						auto &child = tests[j];
						if(!child.valid)
							continue;
						const auto &motion = child.state.m;
						vec2 pos = Position(motion);
						float d = guide.Distance(pos);
						if(d >= 1e18f)
							continue;
						auto key = Key(motion);
						auto prev = closed.find(key);
						if(!child.win && prev != closed.end() && prev->second <= motion.m_Tick)
							continue;
						float projection = dot(Velocity(motion), guide.Flow(pos));
						float rank = motion.m_Tick + weight * (d - momentum * projection) / 15.f;
						if(!child.win && d >= best && int(open.size()) >= cap && rank >= open.rbegin()->first.first)
							continue;
						child.hist = int(history.size());
						history.push_back({parent.hist, child.edge});
						if(child.win)
						{
							std::vector<int> chain;
							for(int i = child.hist; i > 0; i = history[i].prev)
								chain.push_back(i);
							for(auto k = chain.rbegin(); k != chain.rend(); ++k)
								path.insert(path.end(), history[*k].v.begin(), history[*k].v.end());
							child.hist = 0;
							start = std::move(static_cast<Live &>(child));
							for(auto &[score, n] : open)
								storage.recycle(std::move(n.w));
							for(auto &test : tests)
								storage.recycle(std::move(test.w));
							storage.recycle(std::move(parent.w));
							return true;
						}
						closed[key] = motion.m_Tick;
						best = std::min(best, d);
						open.emplace(std::make_pair(rank, child.hist), std::move(static_cast<Live &>(child)));
						if(int(open.size()) > cap)
						{
							auto worst = std::prev(open.end());
							auto &last = worst->second;
							auto del = closed.find(Key(last.state.m));
							if(del != closed.end() && del->second == last.state.m.m_Tick)
								closed.erase(del);
							storage.recycle(std::move(last.w));
							open.erase(worst);
						}
					}
					storage.recycle(std::move(parent.w));
				}
				return false;
			}

			struct Candidate
			{
				float rank;
				int parent;
				Input in;
				int count;
				SMotion m;
			};
			struct PerParent
			{
				std::vector<Candidate> candidates;
				int ticks = 0;
			};

			// Kinetic and climb each do one stable reduction per generation. Keep only a
			// score and compact sample per proposal. Rebuild survivors into a second frontier.
			bool beam(Batch &pool, Live &root, Path &path, bool rise, vec2 landing)
			{
				const int widthLimit = rise ? 220 : 84;
				const int turns = rise ? lag : 220;
				std::vector<Live> active, next, scratch(pool.threads());
				active.push_back(std::move(root));
				std::vector<PerParent> results(widthLimit);
				std::vector<KEdge> edges(1);
				std::vector<Candidate> all;
				std::vector<int> picked;
				for(auto &s : scratch)
					s.w = storage.get();
				for(int t = 1; t <= turns && !job.stop(expansions); ++t)
				{
					pool.run(int(active.size()), [&](int j, int worker) {
						const auto &parent = active[j];
						auto &work = scratch[worker];
						auto &result = results[j];
						result.candidates.clear();
						result.ticks = 0;
						auto &m = parent.state.m;
						const auto &map = *parent.w->Collision();
						if(rise)
						{
							for(auto action : Actions(m, map))
							{
								if(forward * action.m_Direction < 0 || (action.m_Jump && action.m_Hook && m.m_Net.m_HookState == HOOK_IDLE))
									continue;
								auto in = action.Input({});
								work.restore(parent);
								++result.ticks;
								if(!work.state.tick(*work.w, in))
									continue;
								auto &s = work.state.m;
								vec2 p = Position(s), v = Velocity(s);
								int tile = map.GetPureMapIndex(p);
								if(map.IsEvilTeleport(tile) || map.IsTeleport(tile) || distance(p, Position(m)) > 50)
									continue;
								bool hazard = false;
								for(int k : map.GetMapIndices(Position(m), p))
									hazard |= map.IsEvilTeleport(k) > 0 || map.IsTeleport(k) > 0;
								if(hazard)
									continue;
								float pred = float(std::min(4, lag - t)), desiredY = landing.y - 5;
								float under = std::max(0.f, p.y - desiredY);
								float overshoot = std::max(0.f, desiredY - p.y - pred * v.y - .25f * pred * pred);
								float rank = 1.5f * std::max(0.f, forward * (landing.x - p.x)) + under + overshoot * 2 + std::abs(v.y) * .45f - std::min(forward * v.x, 6.f) * .6f;
								if(t == lag)
									rank = distance(p, landing) + std::abs(v.y) * 2.f + std::max(0.f, forward * (landing.x - p.x) - 2) * 4.f;
								result.candidates.push_back({rank, j, in, 1, s});
							}
						}
						else
						{
							for(auto &in : choices(m, map, t - 1))
							{
								work.restore(parent);
								auto &s = work.state.m;
								for(int i = 1; i <= 4; ++i)
								{
									++result.ticks;
									if(!work.state.tick(*work.w, in))
										break;
									const vec2 p = Position(s);
									int tile = map.GetPureMapIndex(p);
									if(work.w->actor(1)->m_FreezeTime || map.GetTileIndex(tile) == TILE_FREEZE ||
										map.GetFrontTileIndex(tile) == TILE_FREEZE || map.IsEvilTeleport(tile) || map.IsTeleport(tile))
										break;
									if(forward * p.x > gate.right && work.state.r[1].start < 0)
										break;
									if(i == 4 || base(s))
									{
										result.candidates.push_back({score(s, 1, 20.f), j, in, i, s});
										break;
									}
								}
								if(!result.candidates.empty() && base(result.candidates.back().m))
									break;
							}
						}
					});
					all.clear();
					picked.clear();
					expansions += active.size();
					for(size_t j = 0; j < active.size(); ++j)
					{
						auto &result = results[j];
						sims += result.ticks;
						all.insert(all.end(), result.candidates.begin(), result.candidates.end());
					}
					if(!(!all.empty()))
						return false;
					bool done = rise && t == turns;
					if(!rise)
					{
						auto win = std::find_if(all.begin(), all.end(), [this](auto &c) { return base(c.m); });
						if(win != all.end())
						{
							done = true;
							picked.push_back(int(win - all.begin()));
						}
					}
					if(rise)
					{
						// A later, cheaper label can coexist with a previous one until it
						// falls out of the top 220. Preserve both insertion order and ties.
						std::set<std::pair<float, int>> top;
						std::unordered_map<SKey, float, SKeyHash> labels;
						for(int i = 0; i < int(all.size()); ++i)
						{
							auto &c = all[i];
							if(int(top.size()) >= widthLimit && c.rank >= top.rbegin()->first)
								continue;
							auto p = Position(c.m), v = Velocity(c.m);
							auto k = Key(c.m);
							k.m_a[0] = int(p.x);
							k.m_a[1] = int(p.y);
							k.m_a[2] = round_to_int(v.x * 2);
							k.m_a[3] = round_to_int(v.y * 2);
							auto prev = labels.find(k);
							if(prev != labels.end() && prev->second <= c.rank)
								continue;
							labels[k] = c.rank;
							top.emplace(c.rank, i);
							if(int(top.size()) > widthLimit)
								top.erase(std::prev(top.end()));
						}
						for(auto [rank, i] : top)
						{
							picked.push_back(i);
							if(done)
								break;
						}
					}
					else if(!done)
					{
						std::stable_sort(all.begin(), all.end(), [](auto &a, auto &b) { return a.rank < b.rank; });
						std::unordered_set<SKey, SKeyHash> seen;
						std::unordered_map<int, int> bins;
						for(int pass = 0; pass < 2; ++pass)
							for(int i = 0; i < int(all.size()) && int(picked.size()) < widthLimit; ++i)
							{
								auto &c = all[i];
								auto p = Position(c.m), v = Velocity(c.m);
								auto key = Key(c.m);
								key.m_a[2] = round_to_int(v.x);
								key.m_a[3] = round_to_int(v.y);
								int bin = (int(p.y) / 32) * 1000 + int((v.y + 50) / 5) * 10 + (c.m.m_Net.m_Jumped >> 1);
								if((pass == 0 && bins[bin] >= std::max(2, widthLimit / 12)) || !seen.insert(key).second)
									continue;
								++bins[bin];
								picked.push_back(i);
							}
					}
					if(!(!picked.empty()))
						return false;
					while(next.size() > picked.size())
					{
						storage.recycle(std::move(next.back().w));
						next.pop_back();
					}
					next.resize(picked.size());
					for(size_t i = 0; i < next.size(); ++i)
					{
						const auto &c = all[picked[i]];
						Live &dst = next[i];
						if(!dst.w)
							dst.w = storage.get();
						dst.hist = int(edges.size());
						edges.push_back({active[c.parent].hist, c.in, c.count});
						sims += c.count;
					}
					pool.run(int(next.size()), [&](int i, int) {
						const auto &c = all[picked[i]];
						auto &target = next[i];
						target.restore(active[c.parent]);
						for(int k = 0; k < c.count; ++k)
							if(!target.state.tick(*target.w, c.in))
								job.failed = true;
						if(!match(target.state.m, c.m))
							job.failed = true;
					});
					if(done)
					{
						root = std::move(next.front());
						std::vector<int> chain;
						for(int j = root.hist; j; j = edges[j].parent)
							chain.push_back(j);
						for(auto j = chain.rbegin(); j != chain.rend(); ++j)
							for(int k = 0; k < edges[*j].hold; ++k)
								path.push_back({path[path.size() - lag][1], edges[*j].a});
						root.hist = 0;
						for(auto *v : {&active, &next, &scratch})
							for(auto &n : *v)
								storage.recycle(std::move(n.w));
						return true;
					}
					active.swap(next);
				}
				return false;
			}

			Path prepare(World &root, const Landmarks &l, const Route::Field &f, int &syncTick)
			{
				width = f.w;
				height = f.h;
				Base = l.base;
				gate = l.gate;
				forward = l.axis;
				if(forward < 0)
				{
					std::swap(gate.left, gate.right);
					gate.left *= -1;
					gate.right *= -1;
				}
				Node n{};
				Path p;
				if(!(sync(root, n, p)))
					return {};
				syncTick = int(p.size());
				float nearest = Route::INF;
				for(int i = 0; i < width * (height - 1); i++)
				{
					if(!f.thaw[i] || !f.wall[i + width] || i / width * Cell >= Position(n.m).y - 2 * Cell)
						continue;
					auto d = distance(Position(n.m), f.center(i));
					if(d < nearest)
					{
						nearest = d;
						freezeY = i / width * Cell;
					}
				}
				if(!(nearest < Route::INF))
					return {};
				std::vector<unsigned char> target(width * height);
				for(int i = 0; i < width * height; ++i)
					target[i] = i / width * Cell == freezeY && f.thaw[i];
				CBotNet::PfAStarRunContext ctx{};
				ctx.pForbiddenGrid = f.tele.data();
				ctx.pCustomFinishGrid = target.data();
				auto &map = *root.Collision();
				CGuide lift(map, ctx, true);
				Batch pool(std::clamp(job.context.Threads, 1, 32));

				Live probe{storage.get(), Motion(n), 0};
				if(!(probe.w->restore(*n.w)))
					return {};
				if(!solveBatch(pool, probe, p, lift, true, 800, 3.f, 6.f))
					return {};

				ctx.pCustomFinishGrid = nullptr;
				ctx.TargetValid = true;
				ctx.TargetPoint = Base;
				ctx.GoalRadius = 2;
				CGuide route(map, ctx);
				if(!solveBatch(pool, probe, p, route, false, 1024, 4.f, 7.f))
					return {};

				Node seed{};
				seed.w = snapshot(root);
				if(!(phase(*seed.w, seed.r)))
					return {};
				const float runup = forward * f.center(l.approach).x - Cell / 2 + 2 * CCharacterCore::PhysicalSize();
				size_t cut = 0;
				for(auto &frame : p)
				{
					advancePair(*seed.w, frame);
					++cut;
					if(!(phase(*seed.w, seed.r)))
						return {};
					seed.m = capture(*seed.w, 1, seed.r);
					auto *leader = seed.w->actor(1);
					seed.tail.push_back({frame[1], seed.m, leader->m_FreezeTime});
					if(int(seed.tail.size()) > lag)
						seed.tail.pop_front();
					auto point = Position(seed.m);
					if(forward * point.x > runup && f.at(point) / width == l.approach / width && !seed.m.m_Net.m_Jumped &&
						map.IsOnGround(point, CCharacterCore::PhysicalSize()))
						break;
				}
				if(!(cut < p.size() && seed.r[1].start < 0 && int(seed.tail.size()) == lag))
					return {};
				p.resize(cut);
				probe.state = Motion(seed);
				if(!(probe.w->restore(*seed.w)))
					return {};
				if(!beam(pool, probe, p, false, l.landing))
					return {};

				// The next lag frames validate the proposed pair offset in couple().
				// They are a lookahead and never become part of the returned prefix.
				if(!beam(pool, probe, p, true, l.landing))
					return {};

				return p;
			}
			// Match the end of synchronization discovered by the launch search. Preserve
			// movement of the leader while testing shorter offsets for the trailing tee.
			// Both grabbing and non-grabbing prefixes compete on the same objective.
			Path couple(World &root, const Path &p, int pivot)
			{
				const int end = (int)p.size() - lag;
				const int minGap = std::max(1, lag - lag / 4);
				if(!(pivot > 0 && pivot + lag < end))
					return {};
				auto reference = snapshot(root);
				std::vector<SMotion> samples;
				Races r;
				for(int t = 0; t <= (int)p.size(); ++t)
				{
					if(t)
						Duo::applyTick(*reference, p[t - 1]);
					samples.push_back(capture(*reference, 1, r));
				}
				auto equal = [](const SMotion &a, const SMotion &b) {
					return Position(a) == Position(b) && Velocity(a) == Velocity(b) &&
					       a.m_Net.m_Jumped == b.m_Net.m_Jumped && a.m_Net.m_HookState == b.m_Net.m_HookState;
				};
				World work;
				constexpr unsigned seed = 71639331;
				unsigned rng = seed;
				auto roll = [&](int n) {rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;return int(rng%n); };
				Path result;
				int best = pivot + lag, gap = lag;
				int attempts = 0, trials = 0, grabs = 0;
				bool winningPull = false;

				Path path;
				// Evaluate acceleration proposals first. Neutral/other approaches form
				// a second pass when no simultaneous improvement was found.
				for(int pass = 0; pass < 2 && result.empty(); ++pass)
				{
					rng = seed;
					for(int trial = 0; trial < 32000 && !job.stop(expansions); ++trial)
					{
						path.clear();
						int lead = 0;
						bool attached = false;
						int start = roll(15), duration = 1 + roll(8), delay = roll(16), boost = roll(6);
						int neutral = roll(16), neutral2 = roll(20), drag = roll(3);
						std::array<int, 9> index{}, replacement{};
						index.fill(-1);
						if(trial % 3 == 1)
							for(int t = 0; t < 9; ++t)
								if(roll(5) == 0)
								{
									replacement[t] = forward * (roll(2) - 1);
									index[t] = roll(2);
								}
						bool accelerates = boost == 1 && drag < start;
						if(accelerates != (pass == 0))
							continue;
						if(!(work.restore(root)))
							return {};
						++trials;
						for(int t = 0; t < best && t + 1 < end; ++t)
						{
							Pair frame{move(t < delay || t == neutral2 ? 0 : forward), move(t == neutral ? 0 : forward)};
							if(t < 9 && index[t] >= 0)
								frame[index[t]].m_Direction = replacement[t];
							if(lead)
								frame[1] = p[pivot + t - lead][1];
							if(t >= start && t < start + duration && !lead)
							{
								auto &a = frame[1];
								a.m_Hook = 1;
								a.m_TargetX = -forward * 1000;
								a.m_TargetY = 0;
							}
							if(boost == 1 && t >= drag && t < drag + 4 && !lead && !frame[1].m_Hook)
							{
								auto &a = frame[1];
								a.m_Hook = 1;
								a.m_TargetX = forward * 1000;
								a.m_TargetY = 500;
							}
							advancePair(work, frame);
							path.push_back(frame);
							++sims;
							auto *a = work.actor(0)->Core(), *b = work.actor(1)->Core();
							attached |= b->HookedPlayer() == work.cid(0);
							if(!lead && forward * (b->m_Pos.x - samples[pivot].m_Net.m_X) >= 0)
							{
								if(!equal(capture(work, 1, r), samples[pivot]))
									break;
								lead = t + 1;
							}
							if(!lead || forward * (a->m_Pos.x - samples[pivot].m_Net.m_X) < 0)
								continue;
							int g = t + 1 - lead;
							if(g >= minGap && g <= lag && t + 1 < best && equal(capture(work, 0, r), samples[pivot]) &&
								equal(capture(work, 1, r), samples[pivot + g]))
							{
								++attempts;
								bool ok = true;
								for(int j = pivot + g; j < end + g; ++j)
								{
									Pair in{p[j - g][1], p[j][1]};
									advancePair(work, in);
									++sims;
									if(work.invalid || !equal(capture(work, 0, r), samples[j - g + 1]) || !equal(capture(work, 1, r), samples[j + 1]))
									{
										ok = false;
										break;
									}
								}
								if(ok)
								{
									best = t + 1;
									result = path;
									gap = g;
									winningPull = attached;
								}
							}
							break;
						}
						grabs += attached;
						if(!result.empty() && gap < lag && best - gap < pivot)
							break;
					}
				}

				// The ground launch may already be at full speed. Test the existing
				// schedule with a shorter wait even when no faster pull was found.
				if(gap == lag)
					for(int skip = 1; skip <= lag - minGap && !job.stop(expansions); ++skip)
					{
						const auto &idle = p[skip - 1][0];
						if(idle.m_Direction || idle.m_Jump || idle.m_Hook || pivot + lag - skip >= best || !work.restore(root))
							break;
						path.clear();
						const int g = lag - skip;
						for(int j = 0; j < end + g; ++j)
						{
							Pair in{j < pivot + g ? p[j + skip][0] : p[j - g][1], p[j][1]};
							advancePair(work, in);
							++sims;
							if(work.invalid || !equal(capture(work, 1, r), samples[j + 1]) ||
								(j + 1 >= pivot + g && !equal(capture(work, 0, r), samples[j - g + 1])))
								break;
							if(j < end)
								path.push_back(in);
							if(j + 1 == end + g)
								return path;
						}
					}
				if(result.empty())
					return Path(p.begin(), p.begin() + end);
				for(int i = pivot + gap; i < end; ++i)
					result.push_back({p[i - gap][1], p[i][1]});
				return result;
			}
		};
	}
	namespace Route
	{
		void guide(Field &f, vec2 mouth)
		{
			using Item = std::pair<float, int>;
			std::priority_queue<Item, std::vector<Item>, std::greater<Item>> q;
			std::fill(f.dist.begin(), f.dist.end(), INF);
			std::fill(f.step.begin(), f.step.end(), -1);
			int end = f.at(mouth);
			f.dist[end] = 0;
			q.emplace(0, end);
			auto open = [&](int k) { return k >= 0 && k < f.w * f.h && !f.wall[k] && !f.ice[k] && !f.tele[k]; };
			while(!q.empty())
			{
				auto [g, k] = q.top();
				q.pop();
				if(g > f.dist[k])
					continue;
				for(int dx = -1; dx <= 1; dx++)
					for(int dy = -1; dy <= 1; dy++)
					{
						if((!dx && !dy) || !f.inside(k % f.w + dx, k / f.w + dy))
							continue;
						int j = k + dx + dy * f.w;
						if(!open(j) || (dx && dy && (!open(k + dx) || !open(k + dy * f.w))))
							continue;
						float a = g + (dx && dy ? 45.254834f : 32.f);
						if(a < f.dist[j])
						{
							f.dist[j] = a;
							f.step[j] = k;
							q.emplace(a, j);
						}
					}
			}
			for(int k = 0; k < f.w * f.h; k++)
				if(open(k))
				{
					int blocked = 0;
					bool tele = false;
					for(int a : {k - 1, k + 1, k - f.w, k + f.w})
					{
						blocked += !open(a);
						if(a >= 0 && a < f.w * f.h && f.tele[a])
							tele = true;
					}
					f.edge[k] = (blocked >= 2 ? 1 : 0) | (tele ? 2 : 0);
				}
		}

		// End each joint search as soon as both characters are supported on the
		// shoulders of the discovered aperture. Passing through the cell is insufficient.
		bool arrived(World &w, const Field &f, const Landmarks &l)
		{
			return supported(f, l, tee(w, 0)) && supported(f, l, tee(w, 1));
		}

		// The last tile has no distance gradient. Use both players' velocities and
		// the two supports as a sub-tile landing objective. Retain native collision
		// and hook state while trying independent braking inputs for each player.
		Path settle(World &w, const Field &f, const Landmarks &l)
		{
			struct Landing
			{
				Ptr world;
				Path steps;
				float rank;
			};
			std::vector<Landing> active{{copy(w), {}, 0}};
			World work;
			for(int step = 0; step < Cell && !active.empty(); ++step)
			{
				std::vector<Landing> next;
				std::set<std::array<int, 12>> seen;
				for(const auto &parent : active)
				{
					for(int x : {0, 1, -1})
						for(int y : {0, -1, 1})
						{
							reset(work, *parent.world);
							Pair move{neutral(tee(work, 0)->GetLatestInput()), neutral(tee(work, 1)->GetLatestInput())};
							move[0].m_Direction = x;
							move[1].m_Direction = y;
							applyTick(work, move);
							if(!free(work, 0, f) || !free(work, 1, f))
								continue;
							if(arrived(work, f, l))
							{
								auto result = parent.steps;
								result.push_back(move);
								return result;
							}
							float rank = 0;
							std::array<int, 12> key{};
							int left = pos(work, 0).x < pos(work, 1).x ? 0 : 1;
							for(int i : {0, 1})
							{
								auto p = pos(work, i), v = vel(work, i);
								float xGoal = l.mouth.x + (i == left ? -Half : Half);
								float dy = l.mouth.y - p.y;
								rank += std::abs(xGoal - p.x) + .7f * std::abs(xGoal - p.x - 2 * v.x) + .6f * std::abs(dy);
								rank += std::max(0.f, -v.y) * 2.f;
								if(supported(f, l, tee(work, i)))
									rank -= Half;
								key[i * 6 + 0] = int(p.x);
								key[i * 6 + 1] = int(p.y);
								key[i * 6 + 2] = round_to_int(v.x * 4);
								key[i * 6 + 3] = round_to_int(v.y * 4);
								key[i * 6 + 4] = core(work, i).m_HookState;
								key[i * 6 + 5] = core(work, i).m_Jumped;
							}
							if(!seen.insert(key).second)
								continue;
							auto &child = next.emplace_back(Landing{copy(work), parent.steps, rank});
							child.steps.push_back(move);
						}
				}
				std::stable_sort(next.begin(), next.end(), [](const auto &a, const auto &b) { return a.rank < b.rank; });
				if(next.size() > 32)
					next.resize(32);
				active.swap(next);
			}
			return {};
		}

		Path toMouth(World &w, Field &f, const Landmarks &l)
		{
			guide(f, l.mouth);
			Stat st{*w.run};
			constexpr int budget = 1300;
			constexpr float stride = 1150.f;
			Engine e{f, st, 95., 0, false, true};
			Path tail;
			for(int iter = 0; iter < 14 && !w.run->stop(st.exp) && !arrived(w, f, l); ++iter)
			{
				float now = high(f, w);
				int lead = f.metric(pos(w, 0)).d < f.metric(pos(w, 1)).d ? 0 : 1;
				Trial best;
				for(int k = 0; k < 4; ++k)
				{
					e.detail = k / 2;
					int actor = lead ^ (k % 2);
					float step = std::min(stride / (1 + k / 2), now - 40.f);
					Trial choice;
					if(now > stride + 155 || (k >= 2 && now > stride * .5f + 155))
					{
						choice = attempt(e, w, actor, step, budget * (1 + k / 2));
					}
					else
					{
						auto a = e.plan(w, actor, {}, 0.f, INF, budget * 2);
						if(a.path.empty())
							continue;
						auto b = e.plan(w, 1 - actor, a.path, 0.f, 64.f, budget * 2);
						if(b.path.empty())
							continue;
						auto tmp = copy(w);
						int t = 0;
						for(auto &p : b.path)
						{
							applyTick(*tmp, p);
							++t;
							if(arrived(*tmp, f, l))
								break;
						}
						if(!arrived(*tmp, f, l) && high(f, *tmp) < 2 * Cell)
						{
							// First try braking at the proposal endpoint. If one tee
							// has already overshot, retry before entering the cell.
							for(int back : {0, 4, 8, 12})
							{
								int stop = (int)b.path.size() - back;
								if(stop <= 0)
									continue;
								if(back)
								{
									reset(*tmp, w);
									for(int j = 0; j < stop; ++j)
										applyTick(*tmp, b.path[j]);
								}
								auto extra = settle(*tmp, f, l);
								if(extra.empty())
									continue;
								b.path.resize(stop);
								b.path.insert(b.path.end(), extra.begin(), extra.end());
								play(*tmp, extra);
								t = (int)b.path.size();

								break;
							}
							if(!arrived(*tmp, f, l))
							{
								reset(*tmp, w);
								play(*tmp, b.path);
							}
						}
						if(arrived(*tmp, f, l))
						{
							b.path.resize(t);
							choice.path = std::move(b.path);
							choice.remain = 0;
							choice.merit = t * .75f;
						}
						else if(high(f, *tmp) < now - 30 && free(*tmp, 0, f) && free(*tmp, 1, f))
						{
							choice.path = std::move(b.path);
							choice.remain = high(f, *tmp);
							choice.merit = choice.remain + t;
						}
					}
					if(choice.merit < best.merit)
						best = std::move(choice);
					if(best.remain == 0 || best.remain < now - stride * .8f)
						break;
				}
				if(best.path.empty())
					break;
				for(const auto &frame : best.path)
				{
					applyTick(w, frame);
					tail.push_back(frame);
					if(arrived(w, f, l))
						break;
				}
			}
			w.run->expanded += st.exp;
			if(w.invalid || !arrived(w, f, l))
				return {};
			return tail;
		}
	}

	namespace Team
	{
		using namespace Route;
		inline int sign(float x, float tolerance = .05f) { return int(x > tolerance) - int(x < -tolerance); }
		inline uint64_t mix(uint64_t h, uint64_t d) { return h ^ (d + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2)); }
		struct State
		{
			struct Tee
			{
				vec2 p, v;
				Metric m;
				int cell, freeze, grabs;
				bool grounded, ice, stuck;
				float projection;
			} a[2];
			float gap, dist, lag;
			int slow, usable;
			bool ready;
			State(const Field &f, World &w)
			{
				for(int i : {0, 1})
				{
					auto &t = a[i];
					auto &c = core(w, i);
					t.p = c.m_Pos;
					t.v = c.m_Vel;
					t.m = f.metric(t.p);
					t.cell = f.at(t.p);
					t.freeze = tee(w, i)->m_FreezeTime;
					t.grabs = c.HookedPlayer() == w.cid(1 - i) ? 1 - i : -1;
					t.grounded = tee(w, i)->IsGrounded();
					t.ice = f.ice[t.cell];
					t.stuck = t.freeze && t.grounded && t.ice && std::abs(t.v.x) < 1.f && std::abs(t.v.y) < 1.f;
					t.projection = dot(t.v, t.m.flow);
				}
				gap = distance(a[0].p, a[1].p);
				slow = a[1].m.d > a[0].m.d;
				dist = a[slow].m.d;
				lag = dist - a[1 - slow].m.d;
				usable = int(!a[0].freeze) + int(!a[1].freeze);
				ready = usable == 2 && !a[0].ice && !a[1].ice;
			}
			float eval(const Field &f, int mode) const
			{
				float x[2];
				for(int i : {0, 1})
				{
					auto &t = a[i];
					auto &o = a[1 - i];
					float horizon = t.m.tight ? 3.1f : 7.5f;
					if(t.m.turn > 0)
						horizon = std::min(horizon, 2.f + t.m.turn * .05f);
					x[i] = t.m.d - horizon * std::clamp(t.projection, -10.f, 22.f);
					if(t.freeze || t.ice)
					{
						float help = std::clamp(gap - 45.f, 0.f, 250.f);
						float cost = std::min(185.f, 45.f + t.freeze * 1.3f);
						if(!o.freeze && gap < 380.f)
							cost = std::min(cost, 68.f + help * .4f);
						if(f.thaw[t.cell])
							cost = 0;
						if(t.stuck)
							cost += 55.f;
						if(t.ice && t.projection > 2.f)
							cost -= std::min(45.f, t.projection * 4.f);
						if(o.grabs == i)
							cost -= 32.f;
						x[i] += cost;
					}
				}
				float weight = mode == 1 ? .12f : mode == 2 ? .46f :
									      .32f;
				float rank = (1 - weight) * std::max(x[0], x[1]) + weight * std::min(x[0], x[1]);
				if(usable == 1)
				{
					int i = a[0].freeze ? 0 : 1;
					auto &t = a[i];
					auto &o = a[1 - i];
					if(t.stuck || (t.freeze > 40 && length(t.v) < 1.f && !f.thaw[t.cell]))
					{
						float overreach = std::max(0.f, gap - 40.f);
						if(o.m.d < t.m.d + 40)
							rank += overreach * .84f;
						if(o.grabs == i)
							rank -= 32.f;
					}
				}
				return rank;
			}
		};
		struct Move
		{
			Input in;
			float value;
			bool pull, hit;
		};
		struct Options
		{
			std::vector<Move> v;
			void add(Input u, float value, bool pull = false, bool hit = false)
			{
				if(!u.m_Hook && !hit)
				{
					u.m_TargetX = 0;
					u.m_TargetY = -1;
				}
				for(auto &m : v)
					if(u.m_Hook == m.in.m_Hook && u.m_Jump == m.in.m_Jump && u.m_Direction == m.in.m_Direction && u.m_TargetX == m.in.m_TargetX && u.m_TargetY == m.in.m_TargetY && u.m_Fire == m.in.m_Fire)
					{
						m.value = std::max(value, m.value);
						return;
					}
				v.push_back({u, value, pull, hit});
			}
			Options(World &w, const Field &f, const State &s, int i, int mode, int counter)
			{
				auto &a = s.a[i];
				auto &b = s.a[1 - i];
				const auto &c = core(w, i);
				auto base = neutral(tee(w, i)->GetLatestInput());
				if(a.freeze)
				{
					add(base, 0);
					return;
				}
				auto flow = a.m.flow;
				bool rescue = b.freeze && !f.thaw[b.cell] && (b.stuck || (b.freeze > 35 && length(b.v) < 2.f)) && s.gap < 400;
				bool able = !(c.m_Jumped & 1) && (!(c.m_Jumped & 2) || a.grounded);
				bool keep = c.m_HookState == HOOK_GRABBED || c.m_HookState == HOOK_FLYING;
				vec2 dir = flow;
				if(rescue && s.gap > 55 && a.m.d < b.m.d + 65 && a.grabs != 1 - i)
					dir = normalize(b.p - a.p);
				auto j = f.step[a.cell];
				bool shaft = j >= 0 && j % f.w == a.cell % f.w && f.ice[j];
				int desired = sign(dir.x, .16f);
				if(shaft || a.m.tight)
				{
					float dx = (j >= 0 ? f.center(j).x - a.p.x : 0.f) - a.v.x * (shaft ? 1.75f : 1.1f);
					if(shaft || std::abs(dir.x) < .28f)
						desired = sign(dx, 1.f);
				}
				bool wantJump = able && dir.y < -.30f && (a.grounded || a.v.y > -.8f);
				if(rescue && s.gap < 57.f && b.p.y > a.p.y + 20 && b.ice)
					wantJump = able;
				bool use = keep;
				if(c.m_HookState == HOOK_GRABBED)
				{
					auto to = c.m_HookPos - a.p;
					use = length(to) > 39 && dot(to, dir) > 0;
					if(a.grabs >= 0)
						use = b.freeze || dot(a.p - b.p, b.m.flow) > .1f;
				}
				auto make = [&](int d, bool jump, bool hook) {auto m=base;m.m_Direction=d;m.m_Jump=jump;m.m_Hook=hook;return m; };
				add(make(desired, wantJump, use), 6.f);
				add(make(desired, false, false), 4.f);
				add(make(0, false, false), 1.f);
				for(int d : {-1, 0, 1})
					for(int k = 0; k <= int(able); k++)
					{
						float value = (d == desired ? 2.f : 0.f) + (k == int(wantJump) ? 1.f : 0.f);
						add(make(d, k, false), value);
						if(keep)
							add(make(d, k, true), value + (use ? 1.f : -1.f), a.grabs >= 0);
					}
				vec2 delta = b.p - a.p, ray;
				bool together = s.gap < 410 && !c.m_Solo && !core(w, 1 - i).m_Solo && w.Teams()->CanCollide(w.cid(i), w.cid(1 - i));
				bool direct = together && c.m_HookState == HOOK_IDLE && !c.m_HookHitDisabled && visibleHook(w, i, b.p, ray, 6);
				bool canHit = together && s.gap < 64 && !c.m_HammerHitDisabled && !tee(w, i)->GetReloadTimer() && tee(w, i)->GetWeaponGot(WEAPON_HAMMER);
				if(direct || canHit)
				{
					for(int d : {-1, 0, 1})
						for(int k = 0; k <= int(able); k++)
						{
							float value = (d == desired ? 1.f : 0.f) + (k == int(wantJump) ? 1.f : 0.f);
							if(direct)
							{
								auto m = make(d, k, true);
								aim(m, ray);
								add(m, value + (rescue ? 7.f : 0.f), true);
							}
							if(canHit)
							{
								auto m = make(d, k, false);
								switchTo(w, i, WEAPON_HAMMER, m);
								aim(m, delta);
								m.m_Fire = cycle(m.m_Fire, true);
								add(m, value + (b.freeze ? 8.f : -.4f), false, true);
								if(direct || keep)
								{
									m.m_Hook = 1;
									add(m, value + (b.freeze ? 7.f : -.5f), direct || a.grabs >= 0, true);
								}
							}
						}
				}
				if(c.m_HookState == HOOK_IDLE)
				{
					auto all = PfOrdinary::Actions(capture(w, i), *w.Collision());
					struct Aim
					{
						float value;
						Input m;
					};
					std::vector<Aim> aims;
					for(auto &q : all)
					{
						if(!q.m_Hook || q.m_Direction != desired || q.m_Jump)
							continue;
						auto m = q.Input(base);
						auto axis = normalize(vec2(m.m_TargetX, m.m_TargetY));
						vec2 hit;
						w.Collision()->IntersectLineTeleHook(a.p + axis * 42.f, a.p + axis * 380.f, &hit, nullptr);
						float useful = dot(dir, axis) * 2.7f + (axis.y < 0 ? .15f : 0.f) + std::min(1.f, distance(a.p, hit) / 90.f);
						if(distance(a.p, hit) < 47.f)
							useful -= 1.2f;
						aims.push_back({useful, m});
					}
					std::stable_sort(aims.begin(), aims.end(), [](auto &x, auto &y) { return x.value > y.value; });
					for(int k = 0; k < (int)aims.size(); k++)
					{
						if(k >= 5 && mode < 2 && (k + counter) % 5)
							continue;
						auto m = aims[k].m;
						add(m, aims[k].value + 1.2f);
						if(able && (k < 2 || mode == 2))
						{
							m.m_Jump = 1;
							add(m, aims[k].value + (wantJump ? 1.8f : 0.f));
						}
					}
				}
				std::stable_sort(v.begin(), v.end(), [](auto &x, auto &y) { return x.value > y.value; });
			}
		};
		struct Action
		{
			Pair p;
			int duration;
		};
		struct Link
		{
			int parent;
			Action step;
		};
		struct Candidate
		{
			Path path;
			float d = INF;
			float rank = INF;
			bool success = false;
		};
		struct Search
		{
			const Field &f;
			Stat &st;
			double stop;
			bool verbose;
			int mode = 0;
			int width = 384;
			int wait = 0, dead = 0, events = 0, visitedCount = 0;
			std::vector<Ptr> cache;
			Ptr clone(World &w)
			{
				if(cache.empty())
					return copy(w);
				auto a = std::move(cache.back());
				cache.pop_back();
				reset(*a, w);
				return a;
			}
			void discard(Ptr &w)
			{
				if(w && w.use_count() == 1 && cache.size() < 1024)
					cache.push_back(std::move(w));
			}
			bool tick(World &w, Pair &input, int &dt)
			{
				applyTick(w, input);
				++dt;
				++st.sim;
				if(w.invalid)
					return false;
				for(int i : {0, 1})
				{
					auto p = pos(w, i);
					if(!std::isfinite(p.x) || !std::isfinite(p.y) || f.dist[f.at(p)] >= INF * .5f)
						return false;
				}
				return true;
			}
			bool advance(World &w, Action &a, int duration)
			{
				a.duration = 0;
				for(;;)
				{
					auto before0 = capture(w, 0), before1 = capture(w, 1);
					int frozen = (available(w, 0) ? 0 : 1) | (available(w, 1) ? 0 : 2);
					bool hit = (a.p[0].m_Fire & 1) || (a.p[1].m_Fire & 1);
					if(!tick(w, a.p, a.duration))
						return false;
					int after = (available(w, 0) ? 0 : 1) | (available(w, 1) ? 0 : 2);
					if(after)
						++st.frozen;
					if(after == 3)
					{
						++wait;
						while(!available(w, 0) && !available(w, 1))
						{
							if(a.duration >= 205)
							{
								dead++;
								return false;
							}
							if(a.duration > 8 && f.ice[f.at(pos(w, 0))] && f.ice[f.at(pos(w, 1))] && tee(w, 0)->IsGrounded() && tee(w, 1)->IsGrounded() && length(vel(w, 0)) < .55f && length(vel(w, 1)) < .55f)
							{
								++dead;
								return false;
							}
							if(!tick(w, a.p, a.duration))
								return false;
							++st.frozen;
						}
						return true;
					}
					if(hit || a.duration >= duration || frozen != after || change(before0.m_Net, core(w, 0)) || change(before1.m_Net, core(w, 1)))
						return true;
				}
			}
			template<class Function>
			bool enumerate(const Options &a, const Options &b, int tick, int slow, Function send)
			{
				int n = (int)a.v.size(), m = (int)b.v.size();
				int blend = mode == 2 ? 4 : 2;
				auto gen = [&](int i, int j) { return send(Pair{a.v[i].in, b.v[j].in}); };
				for(int i = 0; i < n; i++)
					for(int j = 0; j < m; j++)
					{
						if(i >= blend && j >= blend)
							continue;
						if((i && j) && !(i < blend && j < blend) && mode != 2)
							continue;
						if(!gen(i, j))
							return false;
					}
				if(n > 1 && m > 1 && mode != 2)
				{
					for(int i = 1; i < std::min(n, 10); i++)
					{
						int j = 1 + (i * 7 + tick * 11 + slow * 3) % (m - 1);
						if(i < blend && j < blend)
							continue;
						if(!gen(i, j))
							return false;
					}
				}
				return true;
			}
			Candidate find(World &origin, float stride, int limit)
			{
				State root(f, origin);
				float goal = std::max(.1f, root.dist - stride);
				int start = st.exp;
				std::multiset<Node> q;
				std::unordered_map<uint64_t, int> visited;
				std::vector<Link> links(1);
				links.reserve(24000);
				auto initial = combined(origin, 0, f, true);
				q.insert({clone(origin), 0, 0, 0, initial});
				visited[initial] = 0;
				float best = root.dist;
				int id = 0, bt = 0;
				bool win = false;
				World work;
				while(!q.empty() && st.exp - start < limit && st.sec() < stop && !win)
				{
					Node parent = *q.begin();
					q.erase(q.begin());
					if(auto p = visited.find(parent.key); p != visited.end() && p->second < parent.t)
					{
						discard(parent.world);
						continue;
					}
					++st.exp;
					auto &w = *parent.world;
					State cur(f, w);
					Options a(w, f, cur, 0, mode, st.exp), b(w, f, cur, 1, mode, st.exp);
					enumerate(a, b, st.exp, cur.slow, [&](const Pair &p) {
						reset(work, w);
						Action v{p, 0};
						if(!advance(work, v, mode == 1 ? 3 : 5))
							return true;
						State now(f, work);
						int t = parent.t + v.duration;
						if(now.dist > root.dist + 540 || t > std::max(450.f, 350.f + stride * .45f))
							return true;
						bool better = now.ready && now.dist < best;
						bool solved = now.ready && now.dist <= goal;
						float cost = mode == 1 ? 1.3f : mode == 2 ? .35f :
											    1.75f;
						float rank = (now.eval(f, mode) - root.dist) + cost * t;
						if(!better && q.size() >= (size_t)width && q.rbegin()->rank <= rank)
							return true;
						auto k = combined(work, 0, f, true);
						auto it = visited.find(k);
						if(it != visited.end() && it->second <= t && !solved)
							return true;
						int idx = (int)links.size();
						links.push_back({parent.record, v});
						if(better)
						{
							best = now.dist;
							id = idx;
							bt = t;
						}
						if(solved)
						{
							win = true;
							return false;
						}
						visited[k] = t;
						++visitedCount;
						q.insert({clone(work), t, idx, rank, k});
						if(q.size() > (size_t)width)
						{
							auto old = q.extract(std::prev(q.end()));
							auto &e = old.value();
							auto p = visited.find(e.key);
							if(p != visited.end() && p->second == e.t)
								visited.erase(p);
							discard(e.world);
						}
						return true;
					});
					discard(parent.world);
				}
				while(!q.empty())
				{
					auto old = q.extract(q.begin());
					discard(old.value().world);
				}
				Candidate result;
				result.d = best;
				result.success = win;
				result.path.reserve(bt);
				for(int k = id; k; k = links[k].parent)
				{
					auto &a = links[k].step;
					result.path.insert(result.path.end(), a.duration, a.p);
				}
				std::reverse(result.path.begin(), result.path.end());
				result.rank = best + bt * .75f;
				reset(work, origin);
				play(work, result.path);
				State verify(f, work);
				if(!(verify.dist == best && bt == (int)result.path.size()))
					return {};

				return result;
			}
		};
	}

	namespace Travel
	{
		using namespace Duo;
		struct Progress : Times
		{
			bool finished(int i) const { return finish[i] > 0; }
			int flags() const { return int(finished(0)) | int(finished(1)) << 1 | int(start[0] > 0) << 2 | int(start[1] > 0) << 3; }
			void observe(World &w) { phase(w, w.offset()); }
			bool sameClocks(const Times &b) const
			{
				for(int i : {0, 1})
					if(start[i] != b.start[i] || finish[i] != b.finish[i])
						return false;
				return true;
			}
			void replay(World &w, const Path &commands)
			{
				for(const auto &p : commands)
				{
					applyTick(w, p);
					observe(w);
				}
			}
		};
	}

	namespace Climb
	{
		using namespace Duo;

		constexpr int tile = 32;
		constexpr float body = CCharacterCore::PhysicalSize();
		constexpr float radius = body * .5f;
		inline int sign(float d) { return (d > 0) - (d < 0); }
		inline bool has(const CCollision &c, int cell, int type)
		{
			return c.GetTileIndex(cell) == type || c.GetFrontTileIndex(cell) == type;
		}
		inline bool control(World &w, int i)
		{
			const auto &a = core(w, i);
			return !tee(w, i)->m_FreezeTime && !a.m_DeepFrozen && !a.m_LiveFrozen && !a.m_IsInFreeze &&
			       !has(*w.Collision(), w.Collision()->GetPureMapIndex(a.m_Pos), TILE_FREEZE);
		}

		// x increases into the open shaft. x = 0 is the vertical face of the landing.
		struct Passage
		{
			float edge = 0, landing = 0, base = 0, ceiling = 0, width = 0, shelf = 0;
			int side = 0;
			float x(World &w, int i) const { return (pos(w, i).x - edge) * side; }
			float vx(World &w, int i) const { return vel(w, i).x * side; }
			float rise() const { return base - landing; }
			bool onShelf(World &w, int i) const
			{
				auto &c = *w.Collision();
				return x(w, i) < 0 && x(w, i) > -shelf && std::abs(pos(w, i).y - landing) <= 2 &&
				       has(c, c.GetPureMapIndex(pos(w, i)), TILE_UNFREEZE) && tee(w, i)->IsGrounded() && control(w, i);
			}
			bool done(World &w) const
			{
				for(int i : {0, 1})
					if(!onShelf(w, i) || x(w, i) > -radius || x(w, i) < -shelf + radius ||
						core(w, i).m_HookState != HOOK_IDLE || std::abs(vx(w, i)) > 1.f || std::abs(vel(w, i).y) > .1f)
						return false;
				return true;
			}
		};

		// Follow the lower Unfreeze strip, looking for a contiguous band of freeze
		// with a solid side and an upper Unfreeze lip. No distance field is required.
		inline std::vector<Passage> detect(World &w)
		{
			const auto &c = *w.Collision();
			const int cols = c.GetWidth(), rows = c.GetHeight();
			auto index = [&](int x, int y) { return x + cols * y; };
			auto ice = [&](int x, int y) { return has(c, index(x, y), TILE_FREEZE); };
			auto pad = [&](int x, int y) { return x >= 0 && x < cols && y >= 0 && y + 1 < rows && has(c, index(x, y), TILE_UNFREEZE) &&
							      c.CheckPoint(x * tile + tile / 2, (y + 1) * tile + tile / 2); };
			std::vector<Passage> out;
			const float hook = core(w, 0).m_Tuning.m_HookLength;
			for(int i : {0, 1})
			{
				const int cell = c.GetPureMapIndex(pos(w, i));
				int col = cell % cols, low = cell / cols;
				while(low + 1 < rows && !pad(col, low) && low * tile - pos(w, i).y < hook)
				{
					if(c.CheckPoint(col * tile + tile / 2, low * tile + tile / 2))
						break;
					++low;
				}
				if(!pad(col, low))
					continue;
				int left = col, right = col;
				while(pad(left - 1, low))
					--left;
				while(pad(right + 1, low))
					++right;
				if(pos(w, 1 - i).x < left * tile - radius || pos(w, 1 - i).x >= (right + 1) * tile + radius)
					continue;
				for(int x = left; x <= right; ++x)
				{
					int bottom = low - 1;
					while(bottom > 0 && !ice(x, bottom) && !c.CheckPoint(x * tile + tile / 2, bottom * tile + tile / 2))
						--bottom;
					if(bottom <= 0 || !ice(x, bottom))
						continue;
					int top = bottom;
					while(top > 0 && ice(x, top - 1))
						--top;
					if(top == 0 || bottom - top < 1 || (low + 1 - top) * tile > hook + body * 2)
						continue;
					for(int side : {1, -1})
					{
						if(!pad(x - side, top - 1))
							continue;
						int n = 1, span = 1;
						while(pad(x - (n + 1) * side, top - 1))
							++n;
						for(int j = x + side; j >= left && j <= right; j += side)
						{
							int y = top;
							while(y <= bottom && ice(j, y))
								++y;
							if(y <= bottom)
								break;
							++span;
						}
						if(n * tile < body * 3 || span * tile < body * 3)
							continue;
						Passage g;
						g.edge = (x + (side < 0)) * tile;
						g.side = side;
						g.width = span * tile;
						g.shelf = n * tile;
						g.ceiling = (bottom + 1) * tile;
						g.landing = top * tile - radius - 1;
						g.base = (low + 1) * tile - radius - 1;
						if(pos(w, 0).y > g.landing && pos(w, 1).y > g.landing)
							out.push_back(g);
					}
				}
				if(!out.empty())
					break;
			}
			return out;
		}

		struct Options
		{
			int maxSteps = 500000;
			int maxTicks = 400;
			bool verbose = false;
		};
		struct Result
		{
			bool success = false;
			Path path;
			Passage geometry;
			int lead = -1, steps = 0, launches = 0, landings = 0, pulls = 0, grabs = 0;
		};

		struct Planner
		{
			Options opt;
			Passage g;
			Result result;
			int lead = 0, other = 1;
			World run, jumping, flight, staging, pulling;
			Path path;

			explicit Planner(Options o) : opt(o) { path.reserve(opt.maxTicks); }
			bool budget() const { return result.steps < opt.maxSteps; }
			bool step(World &w, const Pair &u)
			{
				if(!budget() || int(path.size()) >= opt.maxTicks)
					return false;
				applyTick(w, u);
				++result.steps;
				path.push_back(u);
				for(int i : {0, 1})
				{
					if(!tee(w, i))
						return false;
					const vec2 p = pos(w, i);
					const float x = g.x(w, i);
					if(!std::isfinite(p.x) || !std::isfinite(p.y) || x < -g.shelf || x > g.width + body || p.y > g.base + radius || p.y < g.landing - g.rise())
						return false;
				}
				return true;
			}
			bool bottom(World &w, int i) const
			{
				return tee(w, i)->IsGrounded() && std::abs(pos(w, i).y - g.base) <= 2 && control(w, i);
			}
			int steer(World &w, int i, float target) const
			{
				const float error = target - g.x(w, i), vx = g.vx(w, i);
				if(std::abs(error) < 1.5f || (error * vx > 0 && std::abs(error) < std::abs(vx) + 2.f))
					return 0;
				return sign(error) * g.side;
			}
			bool handoff(World &w)
			{
				if(!g.done(w))
					return false;
				// Test release without appending any movement beyond the obstacle.
				auto test = copy(w);
				for(int k = 0; k < 4; ++k)
				{
					applyTick(*test, neutral(*test));
					if(!g.done(*test))
						return false;
				}
				result.path = path;
				result.lead = lead;
				result.geometry = g;
				result.success = true;
				return true;
			}

			// The upper tee can stand just beyond the lip while one foot is supported.
			// Search jump vs hook launch, horizontal approach and when to run inland.
			bool rescue(World &origin, float lowerX)
			{
				auto start = path.size();
				reset(staging, origin);
				float overhang = .45f * radius;
				const float speed = core(staging, lead).m_Tuning.m_GroundControlSpeed;
				const float shotSpeed = core(staging, lead).m_Tuning.m_HookFireSpeed;
				const float jumpSpeed = core(staging, other).m_Tuning.m_GroundJumpImpulse;
				const float flightTime = std::ceil(g.rise() / shotSpeed);
				const int walk = int((g.width + g.shelf) / speed) + 16;
				bool ready = false;
				for(int t = 0; t < walk && budget(); ++t)
				{
					if(std::abs(g.x(staging, lead) - overhang) < radius * .45f && std::abs(g.vx(staging, lead)) < 1.9f &&
						std::abs(g.x(staging, other) - lowerX) < radius && bottom(staging, other) && tee(staging, lead)->IsGrounded())
					{
						ready = true;
						break;
					}
					auto u = neutral(staging);
					u[lead].m_Direction = steer(staging, lead, overhang);
					u[other].m_Direction = steer(staging, other, lowerX);
					if(!step(staging, u) || pos(staging, lead).y > g.landing + 2.f)
						break;
				}
				if(!ready)
				{
					path.resize(start);
					return false;
				}

				auto pivot = path.size();
				const int separation = int(std::ceil((g.base - g.ceiling) / jumpSpeed));
				// Negative delay starts the hook while the partner is still grounded.
				for(int probe = 0; probe <= separation + int(flightTime); ++probe)
				{
					int delay = probe <= separation ? probe : separation - probe;
					for(int lateral : {0, 1, -1})
						for(float retreat : {.55f, .75f, .35f, 1.f})
						{
							if(!budget())
							{
								path.resize(start);
								return false;
							}
							++result.pulls;
							reset(pulling, staging);
							path.resize(pivot);
							const int j = std::max(0, -delay), h = std::max(0, delay);
							bool caught = false, cleared = false, thawed = false;
							const float rest = std::min(g.shelf * .75f, std::max(4.f * body, g.rise() * .50f));
							const float room = std::min(g.shelf * .28f, rest * .44f);
							for(int t = 0; t < opt.maxTicks && budget(); ++t)
							{
								auto &w = pulling;
								auto u = neutral(w);
								float dy = pos(w, other).y - pos(w, lead).y;
								bool back = caught && (dy < g.rise() * retreat || cleared);
								u[lead].m_Direction = steer(w, lead, back ? -rest : overhang);
								if(!cleared && t >= h)
								{
									u[lead].m_Hook = 1;
									vec2 ray = pos(w, other) - pos(w, lead);
									if(t == h)
										ray.x += flightTime * (lateral * float(core(w, other).m_Tuning.m_AirControlSpeed) + g.vx(w, other)) * .5f * g.side;
									aim(u[lead], ray);
								}
								u[other].m_Jump = t == j;
								u[other].m_Direction = thawed ? steer(w, other, -room) : (t >= j ? g.side * lateral : 0);
								if(!step(w, u) || !control(w, lead) || pos(w, lead).y > g.landing + 2.f)
									break;
								if(!caught && core(w, lead).HookedPlayer() == w.cid(other))
								{
									caught = true;
									++result.grabs;
								}
								if(!caught && t > h + flightTime + 1)
									break;
								if(caught && g.x(w, other) < -radius && pos(w, other).y <= g.landing + 1)
									cleared = true;
								if(cleared && g.onShelf(w, other))
									thawed = true;
								if(thawed && handoff(w))
									return true;
								if(t > j && pos(w, other).y > g.landing + body && vel(w, other).y > 1.f && caught)
									break;
								if(!thawed && t > j && bottom(w, other))
									break;
								if(thawed && !control(w, other))
									break;
								if(t > 2 * g.rise() / jumpSpeed + walk / 2)
									break;
							}
						}
				}
				path.resize(start);
				return false;
			}

			bool landed(World &w)
			{
				++result.landings;

				const float length = core(w, lead).m_Tuning.m_HookLength;
				const float reach = std::sqrt(std::max(0.f, length * length - g.rise() * g.rise()));
				const float center = std::max(2 * body, reach);
				const float limit = g.width - body;
				for(float frac : {1.f, 1.4f, .6f, 1.7f, .33f, 1.2f})
				{
					if(!budget())
						return false;
					const float x = std::clamp(center * frac, body, limit);
					if(rescue(w, x))
						return true;
				}
				return false;
			}

			// Probe only native jumps with an actual hit while the leader is rising.
			bool launch(World &w, int air)
			{
				const auto start = path.size();
				reset(jumping, w);
				const float hook = core(w, lead).m_Tuning.m_HookLength;
				const float near = std::clamp(std::sqrt(std::max(0.f, hook * hook - g.rise() * g.rise())), body, g.width - body);
				while(budget())
				{
					auto u = neutral(jumping);
					u[lead].m_Jump = (path.size() == start);
					u[lead].m_Direction = -g.side;
					u[other].m_Direction = -g.side;
					if(!step(jumping, u))
						break;
					const vec2 delta = pos(jumping, lead) - pos(jumping, other);
					if(-delta.y > body * 2.25f || vel(jumping, lead).y >= 0 || !control(jumping, lead))
						break;
					if(-delta.y < 1.f || length(delta) >= body * 2.25f || tee(jumping, other)->GetReloadTimer())
						continue;
					auto before = path.size();
					reset(flight, jumping);
					++result.launches;
					bool launched = false;
					while(budget())
					{
						auto v = neutral(flight);
						v[lead].m_Direction = air * g.side;
						v[other].m_Direction = steer(flight, other, near);
						if(!launched)
						{
							if(!switchTo(flight, other, WEAPON_HAMMER, v[other]))
								break;
							aim(v[other], delta);
							v[other].m_Fire = cycle(v[other].m_Fire, true);
						}
						if(!step(flight, v))
							break;
						if(!launched && vel(flight, lead).y >= vel(jumping, lead).y)
							break;
						launched = true;
						const float y = pos(flight, lead).y, vy = vel(flight, lead).y;
						if(g.onShelf(flight, lead))
						{
							if(landed(flight))
								return true;
							break;
						}
						if(y > g.landing + body && vy >= 0)
							break;
						if(y > g.landing + radius && tee(flight, lead)->m_FreezeTime && g.vx(flight, lead) >= 0)
							break;
						if(y < g.landing - g.rise() * .85f)
							break;
						if(y > g.landing + radius && vy < 0 && -vy * vy / (2.f * float(core(flight, lead).m_Tuning.m_Gravity)) + y > g.landing + body)
							break;
					}
					path.resize(before);
				}
				path.resize(start);
				return false;
			}

			bool approach(World &origin, float separation)
			{
				path.clear();
				reset(run, origin);
				const float speed = core(run, 0).m_Tuning.m_GroundControlSpeed;
				const float runway = std::min(g.width - separation - body, g.rise() * .85f + speed * 3);
				if(runway < radius)
					return false;
				const float target[2] = {runway, runway + separation};
				int initial = g.x(run, 0) <= g.x(run, 1) ? 0 : 1;
				bool ready = false;
				for(int t = 0; t < opt.maxTicks / 2 && budget(); ++t)
				{
					lead = g.x(run, 0) == g.x(run, 1) ? initial : int(g.x(run, 0) > g.x(run, 1));
					other = 1 - lead;
					if(bottom(run, lead) && bottom(run, other) && !tee(run, other)->GetReloadTimer() &&
						std::abs(g.x(run, lead) - target[0]) < radius * .5f && std::abs(g.x(run, other) - target[1]) < radius * .5f &&
						std::abs(g.vx(run, lead)) < 1.f && std::abs(g.vx(run, other)) < 1.f)
					{
						ready = true;
						break;
					}
					auto u = neutral(run);
					for(int i : {lead, other})
						u[i].m_Direction = steer(run, i, target[i == other]);
					if(!step(run, u))
						break;
				}
				if(!ready)
					return false;

				while(bottom(run, lead) && bottom(run, other) && budget() && g.x(run, lead) > radius)
				{
					if(g.vx(run, lead) < -speed * .75f)
					{
						for(int air : {-1, 0, 1})
							if(launch(run, air))
								return true;
					}
					auto u = neutral(run);
					for(auto &m : u)
						m.m_Direction = -g.side;
					if(!step(run, u))
						break;
				}
				return false;
			}
			Result solve(const World &origin)
			{
				auto w = copy(origin);
				for(const auto &passage : detect(*w))
				{
					g = passage;

					for(float space : {body * 1.6f, body * 1.35f, body * 1.92f})
					{
						if(approach(*w, space))
							return result;
						if(!budget())
							return result;
					}
				}
				return result;
			}
		};

		inline Result solve(const World &origin, Options opt = {})
		{
			return std::make_unique<Planner>(opt)->solve(origin);
		}
	}

	// Joint controls from the caller's live simulation snapshot. Only the diagnostic
	// harness creates synthetic states. All accepted moves use the native world.
	namespace Rise
	{
		using namespace Duo;
		using Route::Field;

		struct Options
		{
			int side = 0; // 0 selects the exit from geometry and field distance, +/-1 forces a side
			int minRows = 8; // minimum height from the upper tee to the exit floor
			int approach = 9; // horizontal search radius in tiles
			int beam = 24;
			int maxSetup = 92;
			int maxTicks = 320;
			int maxSim = 105000;
			int exitPixels = 224; // moving hand-off, automatically limited by available shelf length
			float exitSpeed = 14.f; // minimum signed horizontal speed at a long exit
			bool debug = false;
		};

		struct Shaft
		{
			int left = 0, right = -1; // intersection of the walkable spans in the shaft, inclusive tiles
			int ceiling = 0, lip = 0, side = 0, shelf = 0, nohookRows = 0;
			float edge = 0, score = 0;
			float floor() const { return lip * 32.f; }
			float past(float x) const { return (x - edge) * side; }
			float lane(float x) const { return std::clamp(x, left * 32.f + 14.f, right * 32.f + 17.f); }
			explicit operator bool() const { return left <= right && side != 0; }
		};

		struct Report
		{
			Shaft shaft;
			int candidates = 0, setups = 0, launches = 0, simulated = 0, checked = 0;
			int alignment = -1, strikes = 0, jointStrikes = 0;
			float gain[2]{};
			float exitVx[2]{};
			bool landed = false, moving = false;
		};

		namespace detail
		{
			inline bool open(const Field &f, int x, int y)
			{
				if(!f.inside(x, y))
					return false;
				int k = y * f.w + x;
				return !f.wall[k] && !f.ice[k] && !f.tele[k];
			}

			inline bool nohook(const CCollision &c, int k)
			{
				return c.GetTileIndex(k) == TILE_NOHOOK || c.GetFrontTileIndex(k) == TILE_NOHOOK;
			}

			inline bool solid(const Field &f, const CCollision &c, int x, int y)
			{
				if(!f.inside(x, y))
					return false;
				int t = c.GetTileIndex(y * f.w + x);
				return t == TILE_NOHOOK || t == TILE_SOLID;
			}

			inline bool safe(const Field &f, World &w)
			{
				for(int i : {0, 1})
				{
					auto *ch = tee(w, i);
					if(!ch || ch->m_FreezeTime || ch->Core()->m_IsInFreeze || ch->Core()->m_DeepFrozen || ch->Core()->m_LiveFrozen)
						return false;
					const auto p = ch->Core()->m_Pos;
					if(!std::isfinite(p.x) || !std::isfinite(p.y) || p.x < 0 || p.y < 0 || p.x >= 32 * f.w || p.y >= 32 * f.h)
						return false;
					int j = f.at(p);
					if(f.wall[j] || f.ice[j] || f.tele[j])
						return false;
					const auto &c = *w.Collision();
					constexpr float r = CCharacterCore::PhysicalSize() / 3.f;
					for(float dx : {-r, r})
						for(float dy : {-r, r})
							if(c.GetCollisionAt(p.x + dx, p.y + dy) == TILE_DEATH || c.GetFrontCollisionAt(p.x + dx, p.y + dy) == TILE_DEATH)
								return false;
					int ids[32];
					int n = c.GetMapIndicesBuf(ch->m_PrevPos, p, ids, 32);
					if(n < 0)
						return false;
					for(int jx = 0; jx < n; ++jx)
						if(ids[jx] >= 0 && (f.ice[ids[jx]] || f.tele[ids[jx]]))
							return false;
				}
				return true;
			}
		}

		// Every shaft is a straight run of free columns with at least one no-hook wall
		// and an accessible shelf near the top. A change in width is not a goal by itself.
		inline std::vector<Shaft> candidates(World &src, const Field &f, const Options &cfg = {})
		{
			using namespace detail;
			std::vector<Shaft> out;
			if(!src.Collision() || src.Collision()->GetWidth() != f.w || src.Collision()->GetHeight() != f.h ||
				!safe(f, src) || cfg.minRows < 1 || cfg.approach < 0)
				return out;
			const auto &c = *src.Collision();
			auto a = pos(src, 0), b = pos(src, 1);
			int hi = std::min(f.at(a), f.at(b)) / f.w, lo = std::max(f.at(a), f.at(b)) / f.w;
			const int center = f.at((a + b) * .5f) % f.w;
			int anchor = f.at(a.y > b.y ? a : b) % f.w;
			int first = anchor, last = anchor;
			while(first > 0 && open(f, first - 1, lo))
				--first;
			while(last + 1 < f.w && open(f, last + 1, lo))
				++last;
			const int radius = std::min(cfg.approach, f.w);
			for(int x = std::max(first, center - radius); x <= std::min(last, center + radius); ++x)
			{
				int roof = lo;
				while(roof > 0 && open(f, x, roof - 1))
					--roof;
				if(hi - roof < cfg.minRows + 2)
					continue;
				for(int d : {-1, 1})
				{
					if(cfg.side && cfg.side != d)
						continue;
					for(int y = roof + 2; y <= std::min(hi - cfg.minRows, roof + 12); ++y)
					{
						int across = x;
						while(open(f, across, y) && std::abs(across - x) <= 14)
							across += d;
						if(!solid(f, c, across, y) || !open(f, across, y - 1) || !open(f, across, y - 2))
							continue;
						bool reachable = true;
						for(int col = x; col != across; col += d)
							reachable &= open(f, col, y - 1) && open(f, col, y - 2);
						if(!reachable)
							continue;
						int l = 0, r = f.w - 1, n = 0;
						for(int row = y; row <= lo; ++row)
						{
							int u = x, v = x;
							while(u > 0 && open(f, u - 1, row))
								--u;
							while(v + 1 < f.w && open(f, v + 1, row))
								++v;
							l = std::max(l, u);
							r = std::min(r, v);
							if((u > 0 && nohook(c, u - 1 + row * f.w)) || (v + 1 < f.w && nohook(c, v + 1 + row * f.w)))
								++n;
						}
						if(3 * n < lo - y + 1 || r - l > 13)
							continue;
						int width = 1;
						while(solid(f, c, across + d * width, y) && open(f, across + d * width, y - 1))
							++width;
						Shaft g{l, r, roof, y, d, width, n, (across + (d < 0)) * 32.f};
						const float approach = std::abs(g.lane(a.x) - a.x) + std::abs(g.lane(b.x) - b.x);
						float from = std::max(f.dist[f.at(a)], f.dist[f.at(b)]), to = f.dist[(y - 1) * f.w + across];
						float route = from < Route::INF * .5f && to < Route::INF * .5f ? std::clamp(from - to, -3000.f, 3000.f) : 0.f;
						g.score = .65f * route + 12.f * (hi - y) - .85f * approach - .4f * std::abs(g.edge - g.lane(g.edge));
						bool duplicate = false;
						for(auto &other : out)
							if(other.left == l && other.right == r && other.lip == y && other.edge == g.edge && other.side == d)
							{
								other.ceiling = std::max(other.ceiling, roof);
								duplicate = true;
								break;
							}
						if(!duplicate)
							out.push_back(g);
					}
				}
			}
			std::stable_sort(out.begin(), out.end(), [](const Shaft &a, const Shaft &b) { return a.score > b.score; });
			return out;
		}

		inline Shaft detect(World &src, const Field &f, const Options &cfg = {})
		{
			auto v = candidates(src, f, cfg);
			return v.empty() ? Shaft{} : v.front();
		}

		namespace detail
		{
			inline int sgn(float a, float epsilon = .05f) { return (a > epsilon) - (a < -epsilon); }

			inline float distanceGoal(const Shaft &g, const Options &cfg)
			{
				return g.shelf >= 4 && cfg.exitPixels > 0 ? std::min(float(cfg.exitPixels), g.shelf * 32.f - 48.f) : 0.f;
			}

			inline bool through(World &w, const Shaft &g, const Options &cfg)
			{
				const float d = distanceGoal(g, cfg);
				if(!d)
					return false;
				for(int i : {0, 1})
				{
					if(g.past(pos(w, i).x) < d || pos(w, i).y > g.floor() - 14 || vel(w, i).x * g.side < cfg.exitSpeed || core(w, i).HookedPlayer() >= 0)
						return false;
				}
				return true;
			}

			inline int steer(World &w, int i, float target)
			{
				const float dx = target - pos(w, i).x, vx = vel(w, i).x;
				if(std::abs(dx) < 1.2f && std::abs(vx) < .9f)
					return 0;
				const bool ground = tee(w, i)->IsGrounded();
				const auto &t = core(w, i).m_Tuning;
				const float accel = ground ? float(t.m_GroundControlAccel) : float(t.m_AirControlAccel);
				float brake = std::abs(vx) * .5f * (std::abs(vx) / std::max(.1f, accel) - 1.f);
				if(ground && std::abs(dx) < std::abs(vx) + 2.f && dx * vx >= 0)
					return 0;
				return sgn(dx - sgn(vx) * std::max(.0f, brake), .45f);
			}

			inline Pair prepare(World &w)
			{
				auto u = neutral(w);
				for(int i : {0, 1})
				{
					auto *ch = tee(w, i);
					aim(u[i], pos(w, 1 - i) - pos(w, i));
					if(!ch->GetReloadTimer() && ch->GetActiveWeapon() != WEAPON_HAMMER)
						switchTo(w, i, WEAPON_HAMMER, u[i]);
				}
				return u;
			}

			inline bool ready(World &w)
			{
				for(int i : {0, 1})
				{
					auto *ch = tee(w, i);
					if(ch->GetActiveWeapon() != WEAPON_HAMMER || ch->GetReloadTimer() || (ch->GetLatestInput().m_Fire & 1))
						return false;
					CCharacterFullState s{};
					ch->SaveFullState(&s);
					if(s.m_NumInputs < 1 || s.m_QueuedWeapon >= 0)
						return false;
				}
				return true;
			}

			inline bool supported(World &w, const Shaft &g)
			{
				for(int i : {0, 1})
				{
					auto p = pos(w, i);
					float x = g.past(p.x);
					if(!tee(w, i)->IsGrounded() || std::abs(p.y - (g.floor() - 15)) > 2 || x < -7 || x > g.shelf * 32 + 7 ||
						core(w, i).m_HookState != HOOK_IDLE || std::abs(vel(w, i).x) > 1.8f || std::abs(vel(w, i).y) > .5f)
						return false;
				}
				return true;
			}

			inline bool holds(World &w, World &probe, const Field &f, const Shaft &g, Report &r)
			{
				if(!supported(w, g))
					return false;
				reset(probe, w);
				for(int k = 0; k < 12; ++k)
				{
					applyTick(probe, neutral(probe));
					++r.checked;
					if(!safe(f, probe) || !supported(probe, g))
						return false;
				}
				return true;
			}

			struct Search
			{
				const Field &f;
				const Options &cfg;
				const Shaft &g;
				Report &r;
				Ptr test, flight, probe;
				Search(World &root, const Field &field, const Options &options, const Shaft &s, Report &report) : f(field), cfg(options), g(s), r(report), test(copy(root)), flight(copy(root)), probe(copy(root)) {}

				bool step(World &w, const Pair &u)
				{
					if(r.simulated >= cfg.maxSim || w.run->cancelled())
						return false;
					applyTick(w, u);
					++r.simulated;
					return safe(f, w);
				}

				// Direct hits are resolved before the jump. A lower tee on the floor can
				// match the upper tee's post-hit speed via a ground jump on the same tick.
				int jumpPartner(World &w) const
				{
					const int top = pos(w, 0).y < pos(w, 1).y ? 0 : 1, low = 1 - top;
					auto &a = core(w, top);
					auto &b = core(w, low);
					const float after = a.m_Vel.y + a.m_Tuning.m_Gravity - 11.f * float(b.m_Tuning.m_HammerStrength);
					if((b.m_Jumped & 1) || !w.Collision()->IsOnGround(b.m_Pos, CCharacterCore::PhysicalSize()) || b.m_Jumps == 0)
						return -1;
					return std::abs(after + float(b.m_Tuning.m_GroundJumpImpulse)) < 1.15f ? low : -1;
				}

				// A horizontal error of even one pixel changes the lower actor's impulse.
				bool rendezvous(World &w) const
				{
					auto a = pos(w, 0), b = pos(w, 1), va = vel(w, 0), vb = vel(w, 1);
					float gap = std::abs(a.y - b.y);
					if(a.x != b.x || gap < 35 || gap > 61 || std::max(va.y, vb.y) > 3.f)
						return false;
					if(std::abs(va.y - vb.y) > .6f && jumpPartner(w) < 0)
						return false;
					if(std::abs(a.x - g.lane(a.x)) > 2 || std::abs(va.x - vb.x) > 1.7f)
						return false;
					return ready(w);
				}

				Path turn(World &src, int ticks)
				{
					auto &w = *test;
					Path best;
					float bestCost = 1e9f;
					for(float factor : {.84f, .61f, .44f, .96f, .30f, .51f, .70f, .37f})
					{
						Path path;
						reset(w, src);
						for(int t = 0; t < 64 && t + ticks < cfg.maxTicks && r.simulated < cfg.maxSim; ++t)
						{
							auto u = neutral(w);
							for(int i : {0, 1})
							{
								auto p = pos(w, i);
								const auto &c = core(w, i);
								u[i].m_Direction = g.side;
								if(p.y > g.floor() - 14)
								{
									if(vel(w, i).y > -1 && !(c.m_Jumped & 3))
										u[i].m_Jump = 1;
									continue;
								}
								if(c.m_HookState == HOOK_IDLE && vel(w, i).x * g.side < std::max(cfg.exitSpeed, 14.4f))
								{
									float reach = c.m_Tuning.m_HookLength;
									vec2 delta(reach * factor * g.side, (g.ceiling * 32.f - 1) - p.y);
									aim(u[i], delta);
									u[i].m_Hook = 1;
								}
								else if(c.m_HookState == HOOK_FLYING || (c.m_HookState == HOOK_GRABBED && c.HookedPlayer() < 0 && (c.m_HookPos.x - p.x) * g.side > 48.f && vel(w, i).x * g.side < 14.7f))
									u[i].m_Hook = 1;
							}
							if(!step(w, u))
								break;
							path.push_back(u);
							if(through(w, g, cfg))
							{
								float cost = float(t) - .5f * g.side * (vel(w, 0).x + vel(w, 1).x);
								if(cost < bestCost)
								{
									bestCost = cost;
									best = path;
								}
								break;
							}
							if(std::max(pos(w, 0).y, pos(w, 1).y) > g.floor() + 85 || (best.size() && path.size() > best.size() + 1))
								break;
						}
					}
					return best;
				}

				// Fly using simultaneous partner hits. Continue in the actual simulation
				// through the horizontal turn and braking. Each press is gated by reload.
				Path ascend(World &src, int ticks, int variant)
				{
					auto &w = *flight;
					reset(w, src);
					++r.launches;
					Path tail;
					int leader = pos(w, 0).y < pos(w, 1).y ? 0 : 1;
					const float back = g.shelf == 1 ? (variant == 1 ? -3.f : 1.f) : 16.f;
					const float front = back + (g.shelf == 1 ? 36.f : 40.f);
					bool turning = false;
					const float startY = std::max(pos(w, 0).y, pos(w, 1).y);
					const int jump = jumpPartner(w);
					const float initialX = pos(w, 0).x;
					while(ticks + int(tail.size()) < cfg.maxTicks)
					{
						auto u = prepare(w);
						int top = pos(w, 0).y < pos(w, 1).y ? 0 : 1, low = 1 - top;
						auto a = pos(w, top), b = pos(w, low);
						float h = b.y - g.floor(), gap = b.y - a.y;
						if(b.y > startY + 42 || (!turning && gap > 95) || (turning && h > 50))
							return {};
						if(!turning && a.y <= g.floor() - 14)
						{
							if(distanceGoal(g, cfg) > 0)
							{
								Path out = turn(w, ticks + int(tail.size()));
								if(out.empty())
									return {};
								tail.insert(tail.end(), out.begin(), out.end());
								return tail;
							}
							turning = true;
							leader = top;
						}
						if(!turning)
						{
							const float reach = std::max(40.f, -vel(w, low).y * 2.f + 36);
							bool strike = variant == 1 || h > reach || vel(w, low).y > -7.f;
							if(strike && std::abs(a.x - b.x) <= 1 && gap >= 34 && gap <= 62 && ready(w))
							{
								for(auto &v : u)
									v.m_Fire = cycle(v.m_Fire, true);
								if(tail.empty() && jump >= 0)
									u[jump].m_Jump = 1;
							}
							else if(gap > 42)
							{
								float dv = vel(w, low).y - vel(w, top).y;
								if(dv > .38f || gap > 58)
									u[top].m_Hook = 1;
								else if(dv < -.38f && gap < 53)
									u[low].m_Hook = 1;
							}
							const bool aligned = a.x == b.x && std::abs(vel(w, top).x - vel(w, low).x) < .15f;
							for(int i : {0, 1})
							{
								// Keep both bodies inside the mouth before using the side
								// wall to absorb residual horizontal velocity.
								const float lane = variant == 0 && startY - b.y < 120.f ? g.lane(initialX) : g.lane(g.edge);
								if(variant != 2 || h < 440 || !aligned)
									u[i].m_Direction = steer(w, i, lane);
								if(h < 330 && std::abs(lane - g.edge) < 20)
									u[i].m_Direction = g.side;
							}
						}
						else
						{
							for(int i : {0, 1})
							{
								float dest = g.edge + g.side * (i == leader ? front : back);
								u[i].m_Direction = steer(w, i, dest);
								if(pos(w, i).y > g.floor() - 14 && vel(w, i).y > -1.f && !(core(w, i).m_Jumped & 3))
									u[i].m_Jump = 1;
							}
						}
						if(!step(w, u))
							return {};
						tail.push_back(u);
						if(turning && holds(w, *probe, f, g, r))
							return tail;
						if(!turning && vel(w, low).y > 6 && gap > 62)
							return {};
					}
					return {};
				}

				struct Branch
				{
					Ptr w;
					int rec;
				};
				struct Record
				{
					int parent;
					Pair u;
				};
				struct Move
				{
					float cost;
					int parent, group;
					uint64_t key;
					Pair u;
				};

				float cost(World &w, int &group, uint64_t &key) const
				{
					int top = pos(w, 0).y < pos(w, 1).y ? 0 : 1, low = 1 - top;
					vec2 a = pos(w, top), b = pos(w, low), v = vel(w, top), z = vel(w, low);
					float dx = std::abs(a.x - b.x), dy = b.y - a.y;
					float off = std::abs(a.x - g.lane(a.x)) + std::abs(b.x - g.lane(b.x));
					bool floor = tee(w, low)->IsGrounded();
					bool sync = !(core(w, 0).m_Jumped & 2) && !(core(w, 1).m_Jumped & 2);
					float dv = std::abs(v.y - z.y);
					group = (dy < 15 ? 0 : floor ? 1 :
							sync         ? 2 :
								       3) *
							2 +
						top;
					const float penalty = std::max(0.f, std::max(v.y, z.y) + 2.f);
					float score = 1.5f * off + 1.7f * dx + std::abs(dy - 46.f) + 1.7f * std::abs(v.x - z.x) + (sync || floor ? 1.1f : 8.f) * dv + 2.f * penalty + std::min(8.f, std::abs(a.x - g.lane(g.edge)) * .075f);
					if(!sync && !floor && (dy < 34 || dy > 62))
						score += 28;
					if(dy > 28 && dy < 70 && !floor)
						score += .6f * (v.y + z.y);
					if(dx == 0 && dy >= 35 && dy <= 61)
						score -= 7;
					if(!sync && !floor && (std::max(v.y, z.y) > 1 || dv > 2))
					{
						// A landing makes the jump available again. Keep a lane of
						// candidates seeking the floor under the shaft and braking there.
						score -= .35f * std::min(a.y, b.y) + .55f * (v.y + z.y);
						score += .35f * g.floor();
						group += 8;
					}
					key = uint64_t(group + 1);
					auto add = [&](int k) { key = (key ^ uint32_t(k)) * 1099511628211ULL; };
					for(int i : {0, 1})
					{
						add(int(pos(w, i).x / 3));
						add(int(pos(w, i).y / 5));
						add(round_to_int(vel(w, i).x));
						add(round_to_int(vel(w, i).y));
						add(core(w, i).m_Jumped);
						add(core(w, i).HookedPlayer());
					}
					return score;
				}

				Path run(World &src)
				{
					std::vector<Record> history;
					std::vector<Branch> layer = {{copy(src), -1}}, next;
					std::vector<Move> trials;
					const float lane = g.lane(g.edge);
					for(int t = 0; t <= cfg.maxSetup && t < cfg.maxTicks && !layer.empty() && r.simulated < cfg.maxSim; ++t)
					{
						trials.clear();
						for(int p = 0; p < int(layer.size()) && r.simulated < cfg.maxSim; ++p)
						{
							auto &w = *layer[p].w;
							++r.setups;
							if(rendezvous(w))
							{
								for(int mode = 0; mode < 3; ++mode)
								{
									auto tail = ascend(w, t, mode);
									if(tail.empty())
										continue;
									Path path;
									for(int k = layer[p].rec; k >= 0; k = history[k].parent)
										path.push_back(history[k].u);
									std::reverse(path.begin(), path.end());
									r.alignment = int(path.size());
									path.insert(path.end(), tail.begin(), tail.end());
									return path;
								}
							}
							if(t == cfg.maxSetup)
								continue;
							auto base = prepare(w);
							auto a = pos(w, 0), b = pos(w, 1);
							float dy = std::abs(a.y - b.y), dx = std::abs(a.x - b.x);
							int jump = 0, ground = 0;
							for(int i : {0, 1})
							{
								auto &c = core(w, i);
								if(tee(w, i)->IsGrounded())
									ground |= 1 << i;
								if(!(c.m_Jumped & 1) && (!(c.m_Jumped & 2) || (ground & (1 << i))))
									jump |= 1 << i;
							}
							const int d0 = steer(w, 0, lane), d1 = steer(w, 1, lane);
							auto offer = [&](int u, int v, int up = 0, int pull = 0) {
								if(r.simulated >= cfg.maxSim)
									return;
								auto pair = base;
								pair[0].m_Direction = u;
								pair[1].m_Direction = v;
								for(int i : {0, 1})
								{
									pair[i].m_Jump = (up >> i) & 1;
									pair[i].m_Hook = (pull >> i) & 1;
								}
								reset(*test, w);
								if(!step(*test, pair))
									return;
								Move move{};
								move.cost = cost(*test, move.group, move.key);
								move.parent = p;
								move.u = pair;
								trials.push_back(move);
							};
							offer(d0, d1);
							float mid = g.lane((a.x + b.x) * .5f);
							int m0 = steer(w, 0, mid), m1 = steer(w, 1, mid);
							if(m0 != d0 || m1 != d1)
								offer(m0, m1);
							if(dx < 22 && dy > 25 && dy < 74)
							{
								for(int u : {-1, 0, 1})
									for(int v : {-1, 0, 1})
										if((u != d0 || v != d1) && (u != m0 || v != m1))
											offer(u, v);
							}
							else
							{
								if(d0)
									offer(0, d1);
								if(d1)
									offer(d0, 0);
							}
							for(int i : {0, 1})
								if((jump & (1 << i)) && ((ground & (1 << i)) || (dy > 25 && dy < 90 && vel(w, 1 - i).y < -6)))
								{
									offer(d0, d1, 1 << i);
									if((m0 != d0 || m1 != d1) && dx < 80)
										offer(m0, m1, 1 << i);
								}
							if(jump == 3 && dy > 29 && dy < 68 && dx < 62)
							{
								offer(d0, d1, 3);
								if(m0 != d0 || m1 != d1)
									offer(m0, m1, 3);
								if(dx <= 8)
									for(int u : {-1, 0, 1})
										for(int v : {-1, 0, 1})
											if((u != d0 || v != d1) && (u != m0 || v != m1))
												offer(u, v, 3);
							}
							if(distance(a, b) > 58 && distance(a, b) < 360)
							{
								offer(d0, d1, 0, 1);
								offer(d0, d1, 0, 2);
							}
						}
						std::stable_sort(trials.begin(), trials.end(), [](const Move &a, const Move &b) { return a.cost < b.cost; });
						std::unordered_set<uint64_t> keys;
						int perGroup[16] = {};
						int count = 0;
						for(int pass = 0; pass < 2 && count < cfg.beam; ++pass)
							for(const auto &v : trials)
							{
								if(count >= cfg.beam || r.simulated >= cfg.maxSim)
									break;
								if(!pass && perGroup[v.group] >= std::max(1, cfg.beam / 6))
									continue;
								if(!keys.insert(v.key).second)
									continue;
								++perGroup[v.group];
								auto &prev = layer[v.parent];
								if(count == (int)next.size())
									next.push_back({copy(*prev.w), -1});
								else
									reset(*next[count].w, *prev.w);
								auto &cur = next[count];
								if(!step(*cur.w, v.u))
									continue;
								cur.rec = int(history.size());
								history.push_back({prev.rec, v.u});
								++count;
							}
						next.resize(count);
						layer.swap(next);
					}
					return {};
				}
			};
		}

		// Success includes a fresh continuous replay. Short shelves require a standing
		// landing. A long exit requires both players to cross at the requested speed.
		inline Path plan(World &src, const Field &f, const Options &cfg = {}, Report *out = nullptr)
		{
			Report r;
			auto finish = [&](Path p) {if(out) *out=r; return p; };
			if(!tee(src, 0) || !tee(src, 1) || cfg.maxTicks <= 0 || cfg.maxSim <= 0 || cfg.beam <= 0 ||
				!src.m_WorldConfig.m_PredictWeapons || !src.Teams()->CanCollide(src.cid(0), src.cid(1)))
				return finish({});
			for(int i : {0, 1})
				if(!tee(src, i)->GetWeaponGot(WEAPON_HAMMER) || core(src, i).m_HammerHitDisabled || core(src, i).m_Solo)
					return finish({});
			auto shafts = candidates(src, f, cfg);
			r.candidates = int(shafts.size());
			if(shafts.empty())
				return finish({});
			r.shaft = shafts.front();
			detail::Search search(src, f, cfg, r.shaft, r);
			Path path = search.run(src);
			if(path.empty())
				return finish({});
			auto w = copy(src);
			for(auto &u : path)
			{
				int tick = w->GameTick();
				applyTick(*w, u);
				++r.checked;
				if(!detail::safe(f, *w))
					return finish({});
				int hit = 0;
				for(int i : {0, 1})
					if(tee(*w, i)->GetAttackTick() == tick)
					{
						if(tee(*w, i)->GetActiveWeapon() != WEAPON_HAMMER)
							return finish({});
						++hit;
					}
				r.strikes += hit;
				r.jointStrikes += hit == 2;
			}
			if(!r.jointStrikes)
				return finish({});
			r.moving = detail::through(*w, r.shaft, cfg);
			r.landed = !r.moving && detail::holds(*w, *search.probe, f, r.shaft, r);
			if(!r.moving && !r.landed)
				return finish({});
			for(int i : {0, 1})
			{
				r.gain[i] = pos(src, i).y - pos(*w, i).y;
				r.exitVx[i] = vel(*w, i).x;
			}
			return finish(std::move(path));
		}
	}

	namespace Rooms
	{
		using namespace Team;
		struct Link
		{ int from, to; };
		struct Area
		{
			int kind = 0;
			std::vector<int> cells;
			std::map<int, std::vector<Link>> neighbors;
			int lx = INT_MAX, rx = -1, ty = INT_MAX, by = -1;
			void add(int k, int w)
			{
				cells.push_back(k);
				lx = std::min(lx, k % w);
				rx = std::max(rx, k % w);
				ty = std::min(ty, k / w);
				by = std::max(by, k / w);
			}
		};
		struct Map
		{
			const Field &f;
			std::vector<int> ids;
			std::vector<Area> a;
			int kind(int k) const { return f.wall[k] ? 0 : f.tele[k] ? 3 :
							       f.ice[k]          ? 2 :
										   1; }
			int here(vec2 p) const { return ids[f.at(p)]; }
			int here(World &w, int i) const { return here(pos(w, i)); }
			template<class Fn>
			void each(int k, Fn fn) const
			{
				for(int d : {-1, 1, -f.w, f.w})
				{
					int j = k + d;
					if(j >= 0 && j < (int)ids.size() && std::abs(j % f.w - k % f.w) <= 1)
						fn(j);
				}
			}
			explicit Map(const Field &field) : f(field), ids(f.w * f.h, -1)
			{
				for(int k = 0; k < (int)ids.size(); ++k)
				{
					if(ids[k] != -1 || !kind(k))
						continue;
					int index = ids[k] = (int)a.size();
					auto &r = a.emplace_back();
					r.add(k, f.w);
					r.kind = kind(k);
					for(size_t t = 0; t < r.cells.size(); ++t)
					{
						const int p = r.cells[t];
						each(p, [&](int q) {
							if(!kind(q))
								return;
							if(ids[q] == -1 && kind(q) == r.kind)
							{
								ids[q] = index;
								r.add(q, f.w);
							}
							else if(ids[q] >= 0 && ids[q] != index)
							{
								r.neighbors[ids[q]].push_back({p, q});
								a[ids[q]].neighbors[index].push_back({q, p});
							}
						});
					}
				}
			}
			std::vector<int> along(int k, int n = 100) const
			{
				std::vector<int> result;
				for(; k >= 0 && n > 0; k = f.step[k])
				{
					if(result.empty() || ids[k] != result.back())
					{
						result.push_back(ids[k]);
						--n;
					}
					if(f.tele[k])
						break;
				}
				return result;
			}
			std::vector<int> shortcuts(int id) const
			{
				std::vector<int> out;
				if(id < 0 || a[id].kind != 1)
					return out;
				for(auto &[ice, doors] : a[id].neighbors)
					if(a[ice].kind == 2)
					{
						for(auto &[next, exits] : a[ice].neighbors)
							if(a[next].kind == 1 && next != id)
							{
								float enter = INF, leave = INF;
								for(auto link : doors)
									enter = std::min(enter, f.dist[link.from]);
								for(auto link : exits)
									leave = std::min(leave, f.dist[link.to]);
								if(leave < enter - 50.f)
								{
									out.push_back(ice);
									break;
								}
							}
					}
				return out;
			}
			Field retarget(const std::vector<int> &targets, int id, bool open = false, int alternative = -1) const
			{
				Field r = f;
				std::fill(r.dist.begin(), r.dist.end(), INF);
				std::fill(r.step.begin(), r.step.end(), -1);
				using Item = std::pair<float, int>;
				std::priority_queue<Item, std::vector<Item>, std::greater<Item>> q;
				auto allowed = [&](int k) { return ids[k] >= 0 && (ids[k] == id || ids[k] == alternative || (open && !f.wall[k] && !f.tele[k])); };
				for(int target : targets)
				{
					r.dist[target] = 0;
					q.emplace(0, target);
				}
				while(!q.empty())
				{
					auto [cost, k] = q.top();
					q.pop();
					if(cost > r.dist[k])
						continue;
					for(int dx = -1; dx <= 1; ++dx)
						for(int dy = -1; dy <= 1; ++dy)
						{
							if((!dx && !dy) || !f.inside(k % f.w + dx, k / f.w + dy))
								continue;
							int j = k + dx + dy * f.w;
							if(!allowed(j) || (dx && dy && (!allowed(k + dx) || !allowed(k + dy * f.w))))
								continue;
							float value = cost + (dx && dy ? 45.254834f : 32.f) + (f.ice[k] ? 32.f : 0);
							if(value < r.dist[j])
							{
								r.dist[j] = value;
								r.step[j] = k;
								q.emplace(value, j);
							}
						}
				}
				return r;
			}
		};
		struct Elbow
		{
			int dir, source, ice, target, col, top, y;
			float x() const { return col * 32 + 16.f; }
			float floor() const { return (y + 1) * 32 - 15.f; }
			float approach() const { return top * 32.f; }
			bool crossed(World &w, const Map &g, int i) const { return g.here(w, i) == target; }
			static std::vector<Elbow> detect(const Map &g, int id)
			{
				std::vector<Elbow> e;
				const auto &f = g.f;
				for(int ice : g.shortcuts(id))
				{
					auto &r = g.a[ice];
					for(auto door : r.neighbors.at(id))
					{
						int entry = door.from;
						if(entry - door.to != f.w)
							continue;
						int k = entry;
						while(k + f.w < (int)g.ids.size() && k % f.w > 0 && k % f.w + 1 < f.w && g.ids[k + f.w] == ice && f.wall[k - 1] && f.wall[k + 1])
							k += f.w;
						if(k - entry < 3 * f.w || k + f.w >= (int)g.ids.size() || !f.wall[k + f.w])
							continue;
						for(int d : {1, -1})
						{
							if(!f.inside(k % f.w + d, k / f.w))
								continue;
							int target = g.ids[k + d];
							if(target < 0 || g.a[target].kind != 1 || f.dist[k + d] > f.dist[door.to])
								continue;
							e.push_back({d, id, ice, target, k % f.w, entry / f.w, k / f.w});
						}
					}
				}
				return e;
			}
		};
	}

	namespace Rooms
	{
		struct Ledger
		{
			int steps = 0, tests = 0, hits = 0, recovered = 0, release = 0, best = -100, tosses = 0, walk = 0;
			int maxSteps = 500000;
			bool verbose = false;
			bool ok() const { return steps < maxSteps; }
			void tick(World &w, const Pair &p, Path &u)
			{
				applyTick(w, p);
				u.push_back(p);
				++steps;
			}
		};
		struct Corner
		{
			const Map &g;
			Elbow e;
			Ledger &n;
			int first;
			float x(World &w, int i) const { return e.dir * (pos(w, i).x - e.x()); }
			float z(World &w, int i) const { return pos(w, i).y - e.approach(); }
			bool both(World &w) const
			{
				for(int i : {0, 1})
					if(!e.crossed(w, g, i) || !free(w, i, g.f))
						return false;
				return true;
			}
			Path finish(World &src)
			{
				const int i = first, j = 1 - i;
				auto a = copy(src);
				++n.recovered;
				for(int desired : {118, 165, 83, 205, 55, 36, 185, 265})
					for(int wait : {-32, -16, 0, 4, 10, 20})
					{
						if(!n.ok())
							return {};
						reset(*a, src);
						auto &w = *a;
						Path commands;
						int idle = 0;
						for(int t = 0; t < 255; ++t)
						{
							auto u = neutral(w);
							auto p = pos(w, i), q = pos(w, j);
							float gap = distance(p, q);
							if(available(w, j))
							{
								if(z(w, j) < 40)
								{
									if(tee(w, i)->m_FreezeTime <= -wait && wait < 0 || (wait >= 0 && available(w, i) && idle++ >= wait))
									{
										float dx = x(w, j), vx = vel(w, j).x * e.dir;
										if(dx < -2.f)
											u[j].m_Direction = e.dir;
										if(dx > 1.f)
											u[j].m_Direction = -e.dir;
										if(std::abs(dx) < 3.f && std::abs(vx) > 1)
											u[j].m_Direction = 0;
									}
								}
								else
									u[j].m_Direction = e.dir;
							}
							if(available(w, i))
							{
								if(e.crossed(w, g, i))
								{
									u[i].m_Direction = x(w, i) < desired ? e.dir : 0;
									if(pos(w, j).y >= e.floor() - 40.f && !available(w, j))
									{
										aim(u[i], q - p);
										if(gap > 43.f)
											u[i].m_Hook = 1;
										if(gap < 61.f && e.crossed(w, g, j) && !tee(w, i)->GetReloadTimer())
										{
											switchTo(w, i, WEAPON_HAMMER, u[i]);
											u[i].m_Fire = cycle(u[i].m_Fire, true);
										}
									}
								}
								else
									break;
							}
							n.tick(w, u, commands);
							if(both(w))
							{
								++n.release;
								return commands;
							}
							if(x(w, i) < 14 || pos(w, i).y > e.floor() + 130 || (!available(w, j) && !available(w, i) && !e.crossed(w, g, i)))
								break;
						}
					}
				return {};
			}
			Path push(World &src)
			{
				int i = first, j = 1 - i;
				auto trial = copy(src);
				auto best = copy(src);
				Path record;
				for(int k = 0; k < 5 && n.ok(); ++k)
				{
					int previous = round_to_int(x(*best, i));
					auto origin = copy(*best);
					auto start = record;
					int reach = previous;
					for(int offset : {0, 1, -1, 3, -3, 5, -5, 8, -8, 10, -10, 14, -14, 18, -18, 23, -23, 28, -28, 31, -31, 38, -38, 46, -46, 54, -54})
					{
						if(!n.ok())
							return {};
						reset(*trial, *origin);
						auto &w = *trial;
						Path suffix;
						float length = e.floor() - pos(w, j).y, dx = e.x() - pos(w, j).x;
						auto u = neutral(w);
						auto &v = u[j];
						if(tee(w, j)->GetReloadTimer() || !available(w, j) || !switchTo(w, j, WEAPON_GRENADE, v))
							break;
						aim(v, {dx * 4 - e.dir * (16.f * 4 + offset), length * 4});
						v.m_Fire = cycle(v.m_Fire, true);
						n.tick(w, u, suffix);
						++n.tests;
						if(!tee(w, j)->GetReloadTimer())
							continue;
						for(int step = 1; step < 32; ++step)
						{
							u = neutral(w);
							n.tick(w, u, suffix);
							if(!available(w, j))
								break;
							if(e.crossed(w, g, i))
							{
								++n.hits;

								auto tail = finish(w);
								if(tail.empty())
									break;
								start.insert(start.end(), suffix.begin(), suffix.end());
								start.insert(start.end(), tail.begin(), tail.end());
								n.tosses = k + 1;
								return start;
							}
							if(!tee(w, j)->GetReloadTimer() && !w.FindFirst(World::ENTTYPE_PROJECTILE))
							{
								int shift = round_to_int(x(w, i));
								n.best = std::max(n.best, shift);
								if(shift > reach)
								{
									reach = shift;
									reset(*best, w);
									record = start;
									record.insert(record.end(), suffix.begin(), suffix.end());
								}
								break;
							}
						}
					}
					if(reach <= previous)
						break;
				}
				return {};
			}
		};
	}

	namespace Rooms
	{
		struct Walk
		{
			const Map &g;
			Elbow e;
			Ledger &n;
			Stat &st;
			double deadline;
			bool near(World &w, float limit) const
			{
				for(int i : {0, 1})
				{
					if(g.here(w, i) != e.source || !available(w, i))
						return false;
					auto p = pos(w, i);
					if(std::abs(p.x - e.x()) > limit || p.y > e.approach() - 5 || p.y < e.approach() - limit - 180)
						return false;
					if(std::abs(p.x - e.x()) > 56.f && p.y > e.approach() - 25.f && vel(w, i).y > 0 && !tee(w, i)->IsGrounded())
						return false;
				}
				return true;
			}
			bool drive(World &w, Path &inputs, int variant)
			{
				if(near(w, 162))
					return true;
				std::vector<int> goal{e.col + (e.top - 1) * g.f.w};
				auto field = g.retarget(goal, e.source);
				if(high(field, w) >= INF * .5f)
					return false;
				Search search{field, st, deadline, false};
				for(int j = 0; j < 14 && st.sec() < deadline; ++j)
				{
					float dist = high(field, w);
					if(near(w, 162))
						return true;
					search.mode = (variant + j % 2) % 2;
					auto part = search.find(w, std::min(455.f, std::max(28.f, dist - (dist < 230 ? 10.f : 90.f))), 420);
					if(part.path.empty() || part.d > dist - 12)
						break;
					for(auto &u : part.path)
					{
						applyTick(w, u);
						++n.walk;
						inputs.push_back(u);
						if(near(w, 162))
							return true;
					}
				}
				return near(w, 220);
			}
			static int steer(float x, float v, bool ground, float target)
			{
				float diff = target - x;
				float brake = std::abs(v) * .5f * std::max(0.f, std::abs(v) / (ground ? 2.f : 1.5f) - 1);
				if(ground && std::abs(diff) < std::abs(v) + 1 && diff * v > 0)
					return 0;
				return Team::sign(diff - Team::sign(v) * brake, .55f);
			}
			Path arrange(World &origin)
			{
				auto a = copy(origin);
				int lead = pos(origin, 0).x * e.dir > pos(origin, 1).x * e.dir ? 0 : 1;
				int space = 0;
				for(int j = e.col - e.dir; j >= 0 && j < g.f.w && g.ids[j + (e.top - 1) * g.f.w] == e.source; j -= e.dir)
				{
					if(!g.f.wall[j + e.top * g.f.w])
						break;
					++space;
				}
				const int back = std::max(4, space * 32 - 4);
				for(int i : {lead, 1 - lead})
					for(int pad : {std::min(50, back), 34, 50, 69, 39, 85, 107})
						for(int delay : {0, 8, 20, 30})
							for(int lip : {7, 4, 12, 9})
							{
								if(!n.ok() || st.sec() >= deadline)
									return {};
								int j = 1 - i;
								Corner c{g, e, n, i};
								reset(*a, origin);
								auto &w = *a;
								Path result;
								for(int t = 0; t < 119; ++t)
								{
									bool down = c.z(w, i) > 28;
									if(!available(w, j) || c.z(w, j) > 5 || c.x(w, j) > 21)
										break;
									if(down && !available(w, i) && pos(w, i).y >= e.floor() - 1 && tee(w, j)->IsGrounded() && !tee(w, j)->GetReloadTimer() &&
										std::abs(vel(w, j).x) < .6f && c.x(w, j) <= -3 && c.x(w, j) >= -16)
									{
										auto tail = c.push(w);
										if(tail.empty())
											break;
										result.insert(result.end(), tail.begin(), tail.end());
										return result;
									}
									auto u = neutral(w);
									for(int p : {0, 1})
									{
										if(!available(w, p))
											continue;
										float target = p == i ? 2.f : -(down ? lip : pad);
										float off = c.x(w, p), v = e.dir * vel(w, p).x;
										u[p].m_Direction = e.dir * steer(off, v, tee(w, p)->IsGrounded(), target);
										if(p == i && t < delay)
											u[p].m_Direction = 0;
										if(p == i && off >= -3)
											u[p].m_Direction = off > 2 ? -e.dir : e.dir;
										if(p == j && off >= -3)
											u[p].m_Direction = -e.dir;
										if(p == j && off > -5 && v > 0)
											u[p].m_Direction = -e.dir;
										if(p == i && t == 0 && c.x(w, p) < -140 && tee(w, p)->IsGrounded())
											u[p].m_Jump = 1;
									}
									n.tick(w, u, result);
								}
							}
				return {};
			}
			Path solve(World &src)
			{
				if(g.here(src, 0) != e.source || g.here(src, 1) != e.source)
					return {};
				auto a = copy(src);
				for(int mode : {0, 1})
				{
					reset(*a, src);
					Path prefix;
					if(!drive(*a, prefix, mode))
						continue;

					auto tail = arrange(*a);
					if(tail.empty())
						continue;
					prefix.insert(prefix.end(), tail.begin(), tail.end());
					reset(*a, src);
					play(*a, prefix);
					if(!(Corner{g, e, n, 0}.both(*a)))
						return {};
					return prefix;
				}
				return {};
			}
		};
	}

	namespace Chimney
	{
		using namespace Duo;
		constexpr int tile = 32;
		constexpr float half = CCharacterCore::PhysicalSize() / 2.f;
		struct Shaft
		{
			int col, top, bottom, base, side, span, ledge;
			float x() const { return col * tile + tile / 2; }
			float lip() const { return top * tile - half - 1; }
			float floor() const { return base * tile - half - 1; }
			float along(vec2 p) const { return (p.x - x()) * side; }
		};
		inline bool has(const CCollision &c, int j, int t) { return c.GetTileIndex(j) == t || c.GetFrontTileIndex(j) == t; }
		inline std::vector<Shaft> detect(const CCollision &c)
		{
			int w = c.GetWidth(), h = c.GetHeight();
			auto solid = [&](int x, int y) { return x < 0 || x >= w || y < 0 || y >= h || c.CheckPoint(x * tile + 16, y * tile + 16); };
			auto narrow = [&](int x, int y, int t) { return y >= 1 && y < h - 1 && has(c, x + y * w, t) && !solid(x, y) && solid(x - 1, y) && solid(x + 1, y); };
			std::vector<Shaft> found;
			for(int b = 2; b < h - 2; ++b)
				for(int x = 1; x < w - 1; ++x)
				{
					if(!narrow(x, b, TILE_FREEZE) || narrow(x, b + 1, TILE_UNFREEZE))
						continue;
					int t = b;
					while(narrow(x, t - 1, TILE_UNFREEZE))
					{
						--t;
						if(!narrow(x, t - 1, TILE_FREEZE))
							break;
						--t;
					}
					if(b - t < 3 || !has(c, t * w + x, TILE_UNFREEZE) || solid(x, t - 1))
						continue;
					int floor = b + 1;
					while(!solid(x, floor))
						++floor;
					if(floor >= h || floor <= b + 1)
						continue;
					for(int side : {-1, 1})
					{
						int span = 0;
						while(!solid(x + side * (span + 1), t - 1) && !has(c, x + side * (span + 1) + (t - 1) * w, TILE_FREEZE))
							++span;
						int ledge = 0;
						while(ledge < span && solid(x + side * (ledge + 1), t))
							++ledge;
						if(ledge >= 2)
							found.push_back({x, t, b, floor, side, span, ledge});
					}
				}
			return found;
		}
		inline bool freeControl(World &w, int i)
		{
			const auto &a = core(w, i);
			return !tee(w, i)->m_FreezeTime && !a.m_DeepFrozen && !a.m_LiveFrozen && !a.m_IsInFreeze &&
			       !has(*w.Collision(), w.Collision()->GetPureMapIndex(pos(w, i)), TILE_FREEZE);
		}
		inline bool noContact(World &w)
		{
			for(auto *e = w.FindFirst(World::ENTTYPE_PICKUP); e; e = e->TypeNext())
				for(int i : {0, 1})
					if(distance(e->GetPos(), pos(w, i)) < e->GetProximityRadius() + CPickup::ms_CollisionExtraSize + tee(w, i)->GetProximityRadius())
						return false;
			return true;
		}
		inline bool safe(World &w)
		{
			if(w.invalid)
				return false;
			return noContact(w);
		}
		inline bool finished(World &w, const Shaft &s)
		{
			for(int i : {0, 1})
				if(s.along(pos(w, i)) < tile - half * .5f || std::abs(pos(w, i).y - s.lip()) > 2 || !freeControl(w, i) ||
					!tee(w, i)->IsGrounded() || core(w, i).m_HookState != HOOK_IDLE || std::abs(vel(w, i).x) > 1 || std::abs(vel(w, i).y) > .51f)
					return false;
			return true;
		}
		struct Stats
		{
			Shaft shaft{};
			int attempts = 0, simulated = 0, first = -1;
		};
		struct Options
		{
			int limit = 420;
			bool verbose = false;
			int budget = 30000;
		};

		inline int steer(float delta, float velocity)
		{
			if(std::abs(delta) < 3 || (delta * velocity > 0 && std::abs(delta) <= std::abs(velocity) + 2))
				return 0;
			return delta > 0 ? 1 : -1;
		}
		// Move to the mouth, climb on successive thaw windows and separate on exit.
		// A hook launched at a nearby wall can attach before control is lost again.
		inline Path plan(World &src, Stats *report = nullptr, Options opt = {})
		{
			Stats local;
			Stats &stats = report ? *report : local;
			stats = {};
			if(!tee(src, 0) || !tee(src, 1) || !src.Collision() || !safe(src))
				return {};
			auto candidates = detect(*src.Collision());
			auto w = copy(src);
			for(auto s : candidates)
			{
				bool near = true;
				for(int i : {0, 1})
				{
					auto p = pos(src, i);
					if(p.y > s.floor() + half || p.y < (s.bottom + 1) * tile - 3 * tile || std::abs(p.x - s.x()) > 4 * float(core(src, i).m_Tuning.m_HookLength))
						near = false;
				}
				if(!near)
					continue;
				stats.shaft = s;
				int initial = std::abs(pos(src, 0).x - s.x()) <= std::abs(pos(src, 1).x - s.x()) ? 0 : 1;
				for(float pitch : {6.5f, 7.f, 6.f, 5.5f, 7.5f, 5.f, 8.f, 9.f})
					for(int lag : {3, 6, 10})
						for(int first : {initial, 1 - initial})
						{
							reset(*w, src);
							++stats.attempts;
							Path out;
							bool launched[2] = {}, exiting[2] = {};
							float best[2] = {pos(*w, 0).y, pos(*w, 1).y};
							int stalled[2] = {};
							for(int tick = 0; tick < opt.limit; ++tick)
							{
								if(stats.simulated >= opt.budget)
									return {};
								auto u = neutral(*w);
								for(int i : {first, 1 - first})
								{
									vec2 p = pos(*w, i);
									auto &a = u[i];
									float dx = s.along(p);
									const bool ground = tee(*w, i)->IsGrounded();
									if(p.y <= s.lip() && launched[i])
										exiting[i] = true;
									if(exiting[i])
									{
										float target = (i == first ? std::min(3.f, s.ledge + .1f) : 1.f) * tile;
										a.m_Direction = s.side * steer(target - dx, vel(*w, i).x * s.side);
										if(!ground)
										{
											float v = vel(*w, i).x * s.side;
											float accel = core(*w, i).m_Tuning.m_AirControlAccel;
											float stop = v * std::abs(v) / (2 * std::max(.1f, accel));
											a.m_Direction = s.side * steer(target - dx - stop, v);
											if(dx < tile - half * .5f)
												a.m_Direction = s.side;
										}
										continue;
									}
									bool wait = i != first && !exiting[first] && pos(*w, first).y > s.floor() - lag * tile;
									if(!launched[i])
									{
										a.m_Direction = wait ? s.side * steer(tile * 2.f - dx, s.side * vel(*w, i).x) : (dx >= 0 ? -s.side : s.side);
										// Approach across a strip of floor ice. Keep running and
										// use the air jump when falling toward a frozen column.
										const auto &map = *w->Collision();
										auto hazard = [&](float x) { return has(map, map.GetPureMapIndex(vec2(x, s.floor())), TILE_FREEZE); };
										if(dx > 2 * tile && freeControl(*w, i))
										{
											if(ground && hazard(p.x - s.side * tile))
												a.m_Jump = 1;
											if(!ground && vel(*w, i).y > 3 && p.y > s.floor() - 3 * tile && (hazard(p.x) || hazard(p.x - s.side * tile)))
												a.m_Jump = 1;
										}
										if(wait)
											continue;
										if(ground && std::abs(dx) <= tile / 2 - half && std::abs(p.y - s.floor()) < 2 && freeControl(*w, i))
										{
											launched[i] = true;
											a.m_Jump = 1;
										}
										else
											continue;
									}
									a.m_Direction = 0;
									const auto &c = core(*w, i);
									a.m_Hook = c.m_HookState == HOOK_IDLE || c.m_HookState == HOOK_FLYING ||
										   (c.m_HookState == HOOK_GRABBED && c.HookedPlayer() == -1 && p.y - c.m_HookPos.y > 46);
									// Aim at the outside wall, which continues past the mouth.
									aim(a, vec2(-s.side * 100.f, -100.f * pitch));
									if(vel(*w, i).y > -7 && !ground && !(c.m_Jumped & 2))
										a.m_Jump = 1;
								}
								applyTick(*w, u);
								++stats.simulated;
								out.push_back(u);

								if(!safe(*w))
									break;
								bool fail = false;
								for(int i : {0, 1})
								{
									auto p = pos(*w, i);
									if(!launched[i] || p.y < best[i])
									{
										best[i] = p.y;
										stalled[i] = 0;
									}
									else
										++stalled[i];
									if(p.y > s.floor() + tile || p.y < s.lip() - s.floor() + s.lip() ||
										(launched[i] && !exiting[i] && stalled[i] > 24) || (exiting[i] && p.y > s.lip() + tile && s.along(p) < tile / 2))
										fail = true;
								}
								if(fail)
									break;
								if(exiting[0] && exiting[1] && finished(*w, s))
								{
									bool ok = true;
									for(int k = 0; k < 5; ++k)
									{
										applyTick(*w, neutral(*w));
										if(!safe(*w) || !finished(*w, s))
											ok = false;
									}
									if(ok)
									{
										stats.first = first;
										return out;
									}
									break;
								}
							}
						}
			}
			return {};
		}
	}

	namespace Glide
	{
		using namespace Route;
		struct Barrier
		{
			int entry = -1, exit = -1, axis = 0, count = 0;
			float gate = 0, end = 0, ground = 0;
			int dx = 0, dy = 0;
			float distance(vec2 p) const { return (p.x - gate) * axis; }
			float width() const { return (end - gate) * axis; }
			bool straight() const { return !dy && dx > 0 && count == dx; }
		};
		inline Barrier detect(const Field &f, vec2 p, int range = 32)
		{
			int k = f.at(p);
			for(int n = 0; n <= range && k >= 0 && !f.tele[k]; ++n, k = f.step[k])
			{
				if(!f.ice[k])
					continue;
				Barrier b;
				b.entry = k;
				int j = k;
				while(j >= 0 && f.ice[j] && !f.tele[j] && b.count < 64)
				{
					j = f.step[j];
					b.count++;
				}
				if(j < 0 || f.ice[j] || f.tele[j])
					return {};
				b.exit = j;
				int delta = j % f.w - k % f.w;
				b.dx = std::abs(delta);
				b.dy = std::abs(j / f.w - k / f.w);
				b.axis = (delta > 0) - (delta < 0);
				b.gate = f.center(k).x - 16 * b.axis;
				b.end = f.center(j).x - 16 * b.axis;
				int y = k / f.w;
				while(y < f.h && !f.wall[k % f.w + y * f.w])
					++y;
				b.ground = y * 32.f - 15.f;
				return b;
			}
			return {};
		}
		struct Budget
		{
			Stat &st;
			double stop;
			bool verbose = false;
			bool expired() const { return st.sec() >= stop; }
			bool tick(World &w, Pair const &pair)
			{
				applyTick(w, pair);
				++st.sim;
				for(int i : {0, 1})
				{
					if(!tee(w, i))
						return false;
					auto p = pos(w, i);
					if(!std::isfinite(p.x) || !std::isfinite(p.y))
						return false;
					if(!available(w, i))
						++st.frozen;
				}
				return true;
			}
		};

		struct Item
		{
			Ptr w;
			Path path;
			float score = INF;
		};
		struct Pool
		{
			std::vector<Ptr> cache;
			Ptr get(World &w)
			{
				if(cache.empty())
					return copy(w);
				auto p = std::move(cache.back());
				cache.pop_back();
				reset(*p, w);
				return p;
			}
			void put(Ptr &w)
			{
				if(w && w.use_count() == 1 && cache.size() < 512)
					cache.emplace_back(std::move(w));
			}
			void clear(std::vector<Item> &v)
			{
				for(auto &a : v)
					put(a.w);
				v.clear();
			}
		};
		inline void add(Path &dst, const Path &src) { dst.insert(dst.end(), src.begin(), src.end()); }
		inline bool append(World &w, Path &path, Pair p, Budget &b)
		{
			if(!b.tick(w, p))
				return false;
			path.push_back(p);
			return true;
		}
		inline bool pressAt(World &w, Input &v, int i, int type, vec2 d)
		{
			if(!available(w, i) || tee(w, i)->GetReloadTimer() || !tee(w, i)->GetWeaponGot(type) || !switchTo(w, i, type, v))
				return false;
			aim(v, d);
			v.m_Fire = cycle(v.m_Fire, true);
			return true;
		}
		inline int ahead(World &w, const Barrier &g) { return int(g.axis * (pos(w, 1).x - pos(w, 0).x) > 0); }
		inline float preparation(World &w, const Barrier &g, int lead, float setback)
		{
			float penalty = 0;
			const float gap = g.axis * (pos(w, lead).x - pos(w, 1 - lead).x);
			float speed = core(w, lead).m_Tuning.m_GroundControlSpeed;
			float accel = core(w, lead).m_Tuning.m_GroundControlAccel;
			float required = std::max(0.f, (speed * speed - std::pow(std::max(0.f, vel(w, lead).x * g.axis), 2.f)) / (2 * accel));
			float d = -g.distance(pos(w, lead));
			penalty += std::abs(std::max(setback, required) - d) * .6f + std::max(0.f, required - d) * 1.2f;
			penalty += std::abs(gap - 1.65f * CCharacterCore::PhysicalSize()) * .65f;
			for(int i : {0, 1})
			{
				penalty += std::abs(pos(w, i).y - g.ground) * .8f + std::abs(vel(w, i).y) * .9f;
				penalty += std::abs(vel(w, i).x * g.axis - speed) * (i == lead ? 3.2f : .62f);
			}
			return penalty;
		}
		inline bool past(World &w, const Field &f, const Barrier &g, int i)
		{
			return g.distance(pos(w, i)) >= g.width() && !f.ice[f.at(pos(w, i))] && f.dist[f.at(pos(w, i))] <= f.dist[g.exit] + 95;
		}
		inline bool reached(World &w, const Field &f, const Barrier &g)
		{
			return past(w, f, g, 0) && past(w, f, g, 1) && available(w, 0) && available(w, 1);
		}
		inline Path recover(World &src, const Field &f, const Barrier &g, int lead, Budget &b)
		{
			int tail = 1 - lead;
			World work;
			Path best;
			for(int speed : {1, 0, -1})
				for(int delay : {0, 1, 3, 6})
				{
					if(b.expired())
						return best;
					reset(work, src);
					Path path;
					int regrab = delay;
					for(int n = 0; n < 600 && (!best.size() || n < (int)best.size() - 1); ++n)
					{
						if(reached(work, f, g))
						{
							best = path;
							break;
						}
						auto p = neutral(work);
						auto &c = core(work, lead);
						if(available(work, lead))
						{
							auto d = pos(work, tail) - pos(work, lead);
							float gap = length(d);
							auto &v = p[lead];
							bool held = c.HookedPlayer() == work.cid(tail) || c.m_HookState == HOOK_FLYING;
							bool targetable = gap < float(c.m_Tuning.m_HookLength) - 4;
							if(regrab > 0)
								--regrab;
							else if(held)
								v.m_Hook = 1;
							else if(c.m_HookState == HOOK_IDLE && targetable)
							{
								vec2 ray;
								if(visibleHook(work, lead, pos(work, tail), ray, 6))
								{
									aim(v, ray);
									v.m_Hook = 1;
								}
							}
							bool rescued = past(work, f, g, tail);
							if(held || rescued)
								v.m_Direction = rescued ? 0 : g.axis * (speed == 1 ? 1 : gap > 180 ? 0 :
																     1);
							else if(!targetable || !v.m_Hook)
								v.m_Direction = -g.axis;
							if(speed == -1 && held && gap > 310)
								v.m_Direction = -g.axis;
							if(rescued && gap < 62 && tee(work, tail)->m_FreezeTime > 1)
								pressAt(work, v, lead, WEAPON_HAMMER, d);
						}
						if(available(work, tail) && !past(work, f, g, tail))
							p[tail].m_Direction = g.axis;
						if(!append(work, path, p, b))
							break;
						if(!past(work, f, g, lead) && !available(work, lead) && tee(work, lead)->IsGrounded() && length(vel(work, lead)) < .5f)
							break;
					}
					if(!best.empty())
						break;
				}
			return best;
		}

		inline Path straight(World &src, const Field &f, const Barrier &g, Budget &b)
		{
			World work, flight;
			Pool pool;
			std::vector<Item> q;
			q.push_back({copy(src), {}, 0});
			std::unordered_set<uint64_t> seen;
			int depth = 0;
			float best = -INF;
			int accepted = 0, launches = 0;
			auto tryLaunch = [&](Item &a) -> Path {
				auto &w = *a.w;
				int i = ahead(w, g), o = 1 - i;
				const float x = g.distance(pos(w, i));
				vec2 d = pos(w, o) - pos(w, i);
				float gap = length(d);
				if(x < -46 || x > 22 || gap < 28 || gap > 80 || g.ground - pos(w, i).y > 30 || g.ground - pos(w, o).y > 32)
					return {};
				if(vel(w, i).x * g.axis < 3.f)
					return {};
				for(int type : {WEAPON_GRENADE, WEAPON_HAMMER})
					for(int jump : {0, 1})
					{
						auto pair = neutral(w);
						if(!pressAt(w, pair[i], i, WEAPON_GRENADE, d) || !pressAt(w, pair[o], o, type, -d))
							continue;
						pair[i].m_Direction = pair[o].m_Direction = g.axis;
						pair[i].m_Jump = jump;
						reset(flight, w);
						++launches;
						if(!b.tick(flight, pair) || vel(flight, i).x * g.axis < g.width() * .064f)
							continue;
						++accepted;
						for(int air : {0, 1})
						{
							reset(work, flight);
							Path over{pair};
							for(int k = 0; k < 45; k++)
							{
								auto v = neutral(work);
								for(auto &m : v)
									m.m_Direction = g.axis;
								v[i].m_Jump = k == 0 && air;
								if(!append(work, over, v, b))
									break;
								if(g.distance(pos(work, i)) > best)
									best = g.distance(pos(work, i));
								if(past(work, f, g, i) && !f.ice[f.at(tee(work, i)->m_PrevPos)])
								{
									auto suffix = recover(work, f, g, i, b);
									if(!suffix.empty())
									{
										Path out = a.path;
										add(out, over);
										add(out, suffix);

										return out;
									}
									break;
								}
								if(k > 5 && vel(work, i).x * g.axis < .3f && tee(work, i)->IsGrounded())
									break;
							}
						}
					}
				return {};
			};
			for(; depth < 65 && !q.empty() && !b.expired(); ++depth)
			{
				std::vector<Item> children;
				for(auto &a : q)
				{
					++b.st.exp;
					auto path = tryLaunch(a);
					if(!path.empty())
						return path;
					auto &w = *a.w;
					if(!available(w, 0) || !available(w, 1) || b.expired())
						continue;
					for(int d0 : {g.axis, 0, -g.axis})
						for(int d1 : {g.axis, 0, -g.axis})
						{
							Pair p = neutral(w);
							p[0].m_Direction = d0;
							p[1].m_Direction = d1;
							reset(work, w);
							if(!b.tick(work, p))
								continue;
							int lead = ahead(work, g);
							float forward = g.distance(pos(work, lead));
							if(forward > 20 || forward < -490)
								continue;
							uint64_t key = 0;
							for(int i : {0, 1})
							{
								auto xy = pos(work, i), v = vel(work, i);
								for(int n : {round_to_int(xy.x * .5f), round_to_int(xy.y * .5f), round_to_int(v.x), round_to_int(v.y)})
									key = Team::mix(key, (uint32_t)n);
							}
							if(!seen.insert(key).second)
								continue;
							float score = preparation(work, g, lead, 0.f);
							children.push_back({pool.get(work), a.path, score});
							children.back().path.push_back(p);
						}
				}
				pool.clear(q);
				std::stable_sort(children.begin(), children.end(), [](auto &a, auto &z) { return a.score < z.score; });
				std::map<int, int> lanes;
				for(auto &a : children)
				{
					int lead = ahead(*a.w, g);
					float x = g.distance(pos(*a.w, lead));
					int lane = lead * 500 + int(x / 15) * 2 + int(vel(*a.w, lead).x * g.axis > 0);
					if(q.size() < 110 && lanes[lane]++ < 15)
						q.emplace_back(std::move(a));
				}
				pool.clear(children);
			}

			return {};
		}
	}

	namespace Rungs
	{
		using namespace Team;
		struct Gate
		{
			int id, source, target, side, edge, row, base, span, pad;
			float top() const { return row * 32.f - 15.f; }
			float x(vec2 p) const { return side * (p.x - edge * 32.f); }
			float y(vec2 p) const { return p.y - top(); }
			float bottom() const { return (base - row) * 32.f; }
			float width() const { return 32.f * span; }
			float vx(World &w, int i) const { return vel(w, i).x * side; }
		};
		inline std::vector<Gate> detect(const Rooms::Map &g, int id)
		{
			std::vector<Gate> found;
			if(id < 0 || g.a[id].kind != 1)
				return found;
			const auto &f = g.f;
			for(int ice : g.shortcuts(id))
			{
				auto &r = g.a[ice];
				int y = r.ty;
				if(y != r.by || r.rx - r.lx < 1 || y < 2 || y + 2 >= f.h)
					continue;
				for(int side : {1, -1})
				{
					int x = side > 0 ? r.lx : r.rx, k = y * f.w + x, l = k - side;
					if(!f.inside(x - side, y) || !f.wall[l] || !f.thaw[l - f.w] || g.ids[k + f.w] != id)
						continue;
					int dest = g.ids[l - f.w];
					if(dest < 0 || dest == id || g.ids[k - f.w] != dest || f.dist[l - f.w] >= f.dist[k + f.w])
						continue;
					int pad = 1;
					while(pad < 8 && f.inside(x - (pad + 1) * side, y) && f.wall[l - pad * side] && f.thaw[l - f.w - pad * side])
						++pad;
					int low = 0;
					for(int n = 2; n <= 10 && !low && n + y < f.h; ++n)
					{
						for(int j = -1; j <= r.rx - r.lx + 1; ++j)
						{
							if(!f.inside(x + side * j, y + n))
								continue;
							int b = k + side * j + n * f.w;
							if(g.ids[b - f.w] == id && f.thaw[b - f.w] && f.wall[b])
								low = y + n;
						}
					}
					if(low)
						found.push_back({ice, id, dest, side, x + (side < 0), y, low, r.rx - r.lx + 1, pad});
				}
			}
			return found;
		}
		struct Report
		{
			int tested = 0, landed = 0, caught = 0, steps = 0, passes = 0, attempts = 0;
			bool verbose = false;
		};
		struct Engine
		{
			const Rooms::Map &g;
			Gate e;
			Report &info;
			Stat &st;
			double end;
			bool grounded(World &w, int i) const { return tee(w, i)->IsGrounded(); }
			float x(World &w, int i) const { return e.x(pos(w, i)); }
			float y(World &w, int i) const { return e.y(pos(w, i)); }
			bool up(World &w, int i) const { return g.here(w, i) == e.target && free(w, i, g.f) && y(w, i) < 4; }
			bool done(World &w) const { return up(w, 0) && up(w, 1); }
			bool separate(World &w) const
			{
				for(int i : {0, 1})
				{
					auto &c = core(w, i);
					if(!c.m_CollisionDisabled || !c.m_HookHitDisabled || !c.m_HammerHitDisabled)
						return false;
				}
				return true;
			}
			bool step(World &w, const Pair &p, Path &path)
			{
				applyTick(w, p);
				++info.steps;
				++st.sim;
				path.push_back(p);
				for(int i : {0, 1})
				{
					if(!tee(w, i))
						return false;
					if(y(w, i) > e.bottom() + 18 || y(w, i) < -205 || std::abs(x(w, i)) > e.width() + 1200)
						return false;
				}
				return true;
			}
			void drive(World &w, int i, Input &u, float goal) const
			{
				float dx = goal - x(w, i), v = e.vx(w, i);
				if(std::abs(dx) < 2.f || (dx * v > 0 && std::abs(dx) < std::abs(v) + 1.5f))
					return;
				u.m_Direction = sign(dx) * e.side;
			}
			void lift(World &w, Input &u, int i, float takeoff, int angle, int delay, int phase) const
			{
				if(!available(w, i))
					return;
				float dx = x(w, i), dy = y(w, i), sx = e.vx(w, i), vy = vel(w, i).y;
				const auto &c = core(w, i);
				if(up(w, i))
				{
					drive(w, i, u, -16);
					return;
				}
				bool foot = grounded(w, i);
				bool launch = dy > e.bottom() - 3 && foot && dx < takeoff + 2 && dx > 12;
				bool flying = dy < e.bottom() - 6 || vy < -.75f;
				if(!launch && !flying)
				{
					drive(w, i, u, dx < 18 ? takeoff : -16);
					return;
				}
				u.m_Jump = launch || (!foot && vy >= -4.5f && !(c.m_Jumped & 3) && dy > 38);
				u.m_Direction = dx < 12 && dy > 30 ? 0 : -e.side;
				if(dx < 21 && sx < -5 && dy > 48)
					u.m_Direction = e.side;
				if(phase < delay || angle < 0)
					return;
				if(c.m_HookState == HOOK_IDLE)
				{
					u.m_Hook = 1;
					aim(u, {-e.side * float(angle), -100.f});
				}
				else if(c.m_HookState == HOOK_FLYING || (c.m_HookState == HOOK_GRABBED && c.HookedPlayer() < 0 && c.m_HookPos.y < pos(w, i).y - 46))
					u.m_Hook = 1;
			}
			bool pull(World &w, Pair &p, int high, int time, int variant) const
			{
				int low = 1 - high;
				auto &u = p[high];
				const auto &c = core(w, high);
				auto delta = pos(w, low) - pos(w, high);
				float gap = length(delta);
				float aimX = gap > 64 ? 5.f : -15.f;
				drive(w, high, u, aimX);
				bool hold = c.HookedPlayer() == w.cid(low) || c.m_HookState == HOOK_FLYING;
				if(c.HookedPlayer() == w.cid(low) && vel(w, low).y < -5 && delta.y < 72)
					u.m_Jump = grounded(w, high);
				if(c.m_HookState == HOOK_IDLE && gap > 42)
				{
					vec2 ray;
					if(visibleHook(w, high, pos(w, low), ray, 4))
					{
						aim(u, ray);
						hold = true;
					}
				}
				u.m_Hook = hold;
				if(gap < 62 && !available(w, low) && delta.y <= 43 && !tee(w, high)->GetReloadTimer())
				{
					switchTo(w, high, WEAPON_HAMMER, u);
					aim(u, delta);
					u.m_Fire = cycle(u.m_Fire, true);
				}
				if(available(w, low))
				{
					auto &v = p[low];
					float h = x(w, low);
					v.m_Direction = h < 28 && y(w, low) > 45 ? e.side : -e.side;
					if(grounded(w, low) && (time >= variant || hold))
						v.m_Jump = 1;
					if(y(w, low) < e.bottom() - 14 && vel(w, low).y > -6 && !(core(w, low).m_Jumped & 3))
						v.m_Jump = 1;
				}
				return true;
			}
			Path launch(World &src, int trials)
			{
				auto test = copy(src);
				Path path;
				path.reserve(250);
				int first = x(src, 0) < x(src, 1) ? 0 : 1;
				int tests = info.tested;
				for(int wait : {10, 5, 0, 15, 21, 28, 35})
					for(int offset : {0, 22, -20, 42, -40, 62})
						for(int angle : {80, 25, 45, 0, 10, 65, -1})
							for(int lead : {first, 1 - first})
							{
								if(st.sec() >= end || info.tested - tests >= trials)
									return {};
								reset(*test, src);
								auto &w = *test;
								path.clear();
								++info.tested;
								int high = -1, hand = 0;
								int phase[2] = {};
								bool grab = false;
								float take = std::clamp(e.bottom() * .67f + offset, 38.f, e.width() + 10);
								for(int t = 0; t < 185; ++t)
								{
									auto p = neutral(w);
									if(high >= 0)
									{
										pull(w, p, high, t - hand, wait);
									}
									else
										for(int i : {lead, 1 - lead})
										{
											if(i != lead && t < wait)
											{
												drive(w, i, p[i], e.width() + 12);
												continue;
											}
											lift(w, p[i], i, take, angle, 0, phase[i]);
											if(p[i].m_Jump || phase[i])
												++phase[i];
										}
									if(!step(w, p, path))
										break;
									if(done(w))
										return path;
									if(high >= 0)
									{
										if(!grab && core(w, high).HookedPlayer() == w.cid(1 - high))
										{
											grab = true;
											++info.caught;
										}
										if(!available(w, high) || y(w, high) > 22 || t > hand + 75)
											break;
									}
									else if(up(w, 0) || up(w, 1))
									{
										high = up(w, 0) ? 0 : 1;
										hand = t;
										++info.landed;
									}
									else
									{
										if(!available(w, 0) && !available(w, 1) && vel(w, 0).y >= 0 && vel(w, 1).y >= 0)
											break;
										if(phase[lead] > 47)
											break;
									}
								}
							}
				return {};
			}
			Path individual(World &src)
			{
				if(!separate(src))
					return {};
				auto work = copy(src);
				Path prefix;
				for(int t = 0; t < 160; ++t)
				{
					bool ready = true;
					auto p = neutral(*work);
					for(int i : {0, 1})
					{
						drive(*work, i, p[i], e.width() - 15);
						if(!grounded(*work, i) || !free(*work, i, g.f) || std::abs(x(*work, i) - e.width() + 15) > 4 ||
							std::abs(e.vx(*work, i)) > 1.f || core(*work, i).m_Jumped & 1)
							ready = false;
					}
					if(ready)
						break;
					if(!step(*work, p, prefix) || !separate(*work) || t == 159)
						return {};
				}

				auto base = copy(*work);
				Path shot;
				int cross = 0;
				float nearest = 1e5f;
				for(int sideTime : {6, 5, 7, 4, 8, 3, 9, 2, 1, 0, 10, 11, 12, 13, 14, 15})
					for(int angle : {0, -1, 10, 25, -25, 45, 70, 100, -55})
						for(int air : {8, 12, 6, 14, 10, 16, 4, 0, 2})
						{
							if(st.sec() >= end)
								return {};
							++info.tested;
							reset(*work, *base);
							auto &w = *work;
							shot.clear();
							for(int t = 0; t < 46; ++t)
							{
								auto p = neutral(w);
								for(int i : {0, 1})
								{
									if(!available(w, i))
										continue;
									if(up(w, i))
									{
										drive(w, i, p[i], -16);
										continue;
									}
									auto &c = core(w, i);
									auto &v = p[i];
									v.m_Direction = t >= sideTime ? -e.side : 0;
									v.m_Jump = t == 0 || t == air;
									if(angle != -1)
									{
										v.m_Hook = c.m_HookState == HOOK_IDLE || c.m_HookState == HOOK_FLYING ||
											   (c.m_HookState == HOOK_GRABBED && c.m_HookPos.y < pos(w, i).y - 46);
										aim(v, {-e.side * float(angle), -100.f});
									}
								}
								if(!step(w, p, shot))
									break;
								if(done(w))
								{
									prefix.insert(prefix.end(), shot.begin(), shot.end());
									return prefix;
								}
								if(y(w, 0) < 3)
								{
									++cross;
									nearest = std::min(nearest, x(w, 0));
								}
								if(!available(w, 0) && vel(w, 0).y > 0 && y(w, 0) > 4)
									break;
							}
						}

				return {};
			}
			Path solve(World &src, int trials = 540)
			{
				if(g.here(src, 0) != e.source || g.here(src, 1) != e.source)
					return {};
				auto w = copy(src);
				Path prefix;
				if(separate(src))
				{
					auto p = individual(src);
					if(!p.empty())
						return p;
				}
				bool close = true;
				for(int i : {0, 1})
					if(std::abs(x(src, i) - e.width() / 2) > e.width() + 70)
						close = false;
				if(close)
				{
					auto p = launch(src, trials / 2);
					if(!p.empty())
						return p;
				}
				for(int setup : {0, 1, 2})
				{
					reset(*w, src);
					prefix.clear();
					const bool small = e.width() < 90;
					int lead = x(src, 0) < x(src, 1) ? 0 : 1;
					float a = small ? e.width() - 15.f : e.width() * (setup == 0 ? .47f : setup == 1 ? .83f :
															   .64f);
					float b = small ? e.width() - 15.f : std::min(a + 50, e.width() + 15.f);
					if(e.width() >= 90 && e.span >= 5)
						a = b = e.width() - 15;
					if(setup == 2)
						std::swap(a, b);
					int stood = 0;
					for(int t = 0; t <= 160 && st.sec() < end; ++t)
					{
						auto p = neutral(*w);
						bool ok = true;
						for(int i : {0, 1})
						{
							float target = i == lead ? a : b;
							if(!available(*w, i) || std::abs(x(*w, i) - target) > 6 || std::abs(e.vx(*w, i)) > 1.5f)
								ok = false;
							drive(*w, i, p[i], target);
						}
						if(!(grounded(*w, 0) || grounded(*w, 1)))
							ok = false;
						if(ok || t == 125)
						{
							if(stood++ == setup || t == 125)
							{
								if(separate(*w))
								{
									auto tail = individual(*w);
									if(tail.empty())
										return {};
									prefix.insert(prefix.end(), tail.begin(), tail.end());
									return prefix;
								}
								auto tail = launch(*w, trials);
								if(!tail.empty())
								{
									prefix.insert(prefix.end(), tail.begin(), tail.end());
									return prefix;
								}
								break;
							}
						}
						if(!step(*w, p, prefix))
							break;
					}
				}
				return {};
			}
		};
	}

	// A hanging load is towed across the upper ledge. The return tow grabs
	// through the lower platform while the other player drops into the entrance.
	namespace Slope
	{
		using namespace Route;

		struct Crossing
		{
			int source = -1, ice = -1, target = -1, axis = 0;
			float lip = 0, mouth = 0, farSide = 0;
			float x(vec2 p) const { return axis * p.x; }
			float span() const { return farSide - lip; }
			bool valid() const { return axis != 0; }
			bool done(World &w, const Rooms::Map &g) const
			{
				for(int i : {0, 1})
					if(g.here(w, i) != target || !free(w, i, g.f))
						return false;
				return true;
			}
		};

		// Restrict this manoeuvre to descending, laterally offset passages with a
		// hook-through floor and an accessible lower room on the approach side.
		inline Crossing detect(World &w, const Rooms::Map &g)
		{
			const auto &f = g.f;
			for(int i : {0, 1})
			{
				auto path = g.along(f.at(pos(w, i)), 3);
				if(path.size() != 3 || *std::min_element(path.begin(), path.end()) < 0)
					continue;
				auto &r = g.a[path[1]];
				if(r.kind != 2 || g.a[path[0]].kind != 1 || g.a[path[2]].kind != 1)
					continue;
				int other = g.here(w, 1 - i);
				if(other != path[0] && other != path[1])
					continue;
				auto entry = r.neighbors.find(path[0]), exit = r.neighbors.find(path[2]);
				if(entry == r.neighbors.end() || exit == r.neighbors.end())
					continue;
				for(auto top : entry->second)
					for(auto low : exit->second)
					{
						if(top.to + f.w != top.from || low.from + f.w != low.to)
							continue;
						int dx = low.from % f.w - top.from % f.w;
						if(std::abs(dx) < 4 || low.from / f.w - top.from / f.w < 2)
							continue;
						Crossing c{path[0], path[1], path[2], dx > 0 ? 1 : -1};
						c.mouth = f.center(top.from).y - 16.f;
						c.lip = -INF;
						c.farSide = INF;
						for(auto a : entry->second)
							if(a.to + f.w == a.from && a.from / f.w == top.from / f.w)
								c.lip = std::max(c.lip, c.x(f.center(a.from)) + 16.f - CCharacterCore::PhysicalSize() * .5f - 1.f);
						for(auto a : exit->second)
							if(a.from + f.w == a.to && a.from / f.w == low.from / f.w)
								c.farSide = std::min(c.farSide, c.x(f.center(a.from)) - 16.f + CCharacterCore::PhysicalSize() * .5f);
						if(c.span() < 96.f)
							continue;
						int openings = 0;
						for(int cell : r.cells)
						{
							int j = cell + f.w;
							if(j + f.w >= (int)g.ids.size() || !f.wall[j] || g.ids[j + f.w] != c.target)
								continue;
							if(w.Collision()->GetFrontTileIndex(j) == TILE_THROUGH_CUT)
								++openings;
						}
						if(openings >= 2)
							return c;
					}
			}
			return {};
		}

		struct Result
		{
			Path path; // Replace exactly 'rewind' pairs at the end of the caller's history.
			int rewind = 0, first = -1, release = 0, thaw = 0;
			int added() const { return int(path.size()) - rewind; }
			explicit operator bool() const { return !path.empty(); }
		};

		struct Planner
		{
			const Rooms::Map &g;
			Stat &st;
			double stop;
			bool verbose = false;
			int attempts = 0, crossed = 0, returns = 0, solved = 0;
			bool expired() const { return st.sec() >= stop; }

			bool tick(World &w, Path &path, const Pair &p)
			{
				if((st.sim & 63) == 0 && expired())
					return false;
				applyTick(w, p);
				++st.sim;
				path.push_back(p);
				for(int i : {0, 1})
				{
					if(!tee(w, i))
						return false;
					auto pt = pos(w, i);
					if(!std::isfinite(pt.x) || !std::isfinite(pt.y) || g.here(pt) < 0)
						return false;
				}
				if(!available(w, 0) || !available(w, 1))
					++st.frozen;
				return true;
			}
			struct Launch
			{
				int first = 0, release = 0;
				Path path;
				Ptr world;
			};

			// Plan the return in the same world as the falling first tee. Shifting
			// the turnaround by a few pixels changes both step clearance and hook angle.
			void finish(const Launch &a, const Crossing &c, Result &best, int trials)
			{
				const int low = a.first, high = 1 - low;
				const float reach = core(*a.world, low).m_Tuning.m_HookLength;
				World w;
				Path path;
				path.reserve(480);
				int initial = returns;
				for(int turn : {5, 15, -5, 0, 10, -15, 20, -30, 30})
				{
					if(expired() || returns - initial >= trials)
						return;
					bool missed = false;
					for(float offset : {.74f, .62f, .46f, .81f, .32f, .53f})
						for(int jump : {3, 0, -1, 6})
						{
							if(missed)
								break;
							if(expired() || returns - initial >= trials)
								return;
							++returns;
							++st.exp;
							reset(w, *a.world);
							path.clear();
							int near = -1, firstFree = -1;
							bool fallen = false, tug = false, tried = false, ran = false;
							const float stand = c.lip + offset * reach;
							const int cap = std::min(420, best ? int(best.path.size()) - int(a.path.size()) : 420);
							for(int n = 0; n < cap; ++n)
							{
								auto p = neutral(w);
								auto &u = p[high];
								auto &v = p[low];
								if(!fallen)
								{
									if(near < 0 && c.x(pos(w, high)) <= c.lip + turn)
										near = n;
									u.m_Direction = near < 0 ? -c.axis : c.axis;
									if(!ran && tee(w, high)->IsGrounded() && c.x(pos(w, high)) > c.lip + 64.f)
									{
										u.m_Jump = 1;
										ran = true;
									}
								}
								if(available(w, low) && g.here(w, low) == c.target)
								{
									if(firstFree < 0)
										firstFree = n;
									if(!tried && near >= 0 && n - near >= jump && jump >= 0)
									{
										v.m_Jump = 1;
										tried = true;
									}
									const auto &ch = core(w, low);
									if(!tug)
									{
										float dx = stand - c.x(pos(w, low));
										v.m_Direction = c.axis * Team::sign(dx, 10.f);
									}
									else
										v.m_Direction = c.axis;
									if(ch.HookedPlayer() == w.cid(high) || ch.m_HookState == HOOK_FLYING)
										v.m_Hook = 1;
									else if(near >= 0 && ch.m_HookState == HOOK_IDLE)
									{
										vec2 ray;
										if(visibleHook(w, low, pos(w, high), ray, 5))
										{
											v.m_Hook = 1;
											aim(v, ray);
										}
									}
								}
								if(!tick(w, path, p))
									break;
								if(firstFree >= 0 && !free(w, low, g.f))
									break;
								if(!fallen)
									fallen = g.here(w, high) == c.ice || !available(w, high);
								tug |= core(w, low).HookedPlayer() == w.cid(high);
								if(c.done(w, g))
								{
									++solved;
									if(!best || a.path.size() + path.size() < best.path.size())
									{
										best.path = a.path;
										best.path.insert(best.path.end(), path.begin(), path.end());
										best.first = low;
										best.release = a.release;
										best.thaw = int(a.path.size()) + firstFree;
									}
									break;
								}
								if(n > 100 && !fallen && !tug)
								{
									missed = true;
									break;
								}
								if(n > 125 && !tug)
									break;
								if(fallen && n > 90 && c.x(pos(w, high)) < c.lip + 20.f && tee(w, high)->IsGrounded() && std::abs(vel(w, high).x) < .1f)
									break;
							}
						}
				}
			}
			// Travel at full speed on the shelf once the load falls sufficiently far.
			// The load can coast over the exit before its partner reaches the far wall.
			Result search(World &src, int effort = 1)
			{
				auto c = detect(src, g);
				Result result;
				if(expired() || !c.valid())
					return {};
				int first = distance(pos(src, 1), vec2(c.axis * c.lip, c.mouth)) < distance(pos(src, 0), vec2(c.axis * c.lip, c.mouth));
				World w, coast;
				Path path;
				path.reserve(175);
				int accepted = 0;
				for(int low : {first, 1 - first})
				{
					int high = 1 - low;
					if(!available(src, high) || core(src, high).m_Solo || core(src, low).m_Solo)
						continue;
					if(std::abs(c.x(pos(src, low)) - c.lip) > 145.f || std::abs(pos(src, low).y - c.mouth) > 165.f)
						continue;
					// When already on the ledge a brief wall hook before the partner
					// grab can change the pull enough to clear an overhanging step.
					struct Approach
					{ int delay, setup, lower, hold, wall, slope; };
					std::vector<Approach> choices;
					choices.reserve(1200);
					if(tee(src, high)->IsGrounded() && core(src, high).m_HookState == HOOK_IDLE)
					{
						for(int wall : {1, 2, 3})
							for(int pause : {1, 2, 3, 5})
								for(int slope : {10, 15, 20, 30, 50})
									for(int lower : {1, 0, -1})
										choices.push_back({wall + pause, 0, lower, 0, wall, slope});
					}
					for(int delay : {0, 1, 3, 5, 7, 9, 11, 13, 15, 2, 4, 6, 8, 10, 12})
						for(int setup : {0, -2, -4, -6, -1, -3, -5, 3, 5, -8})
							for(int lower : {1, 0, -1})
								for(int hold : {0, 1})
									choices.push_back({delay, setup, lower, hold, 0, 0});
					for(auto [delay, setup, lower, hold, wall, slope] : choices)
					{
						if(expired() || (result && accepted >= std::max(1, effort)))
							return result;
						++st.exp;
						++attempts;
						reset(w, src);
						path.clear();
						bool grabbed = false;
						int threshold = 0;
						for(int n = 0; n < 100; n++)
						{
							auto u = neutral(w);
							auto &z = u[high];
							z.m_Direction = n >= std::abs(setup) ? c.axis : setup < 0 ? -c.axis :
														    0;
							if(n < wall)
							{
								z.m_Hook = 1;
								aim(z, vec2(c.axis * 100, slope));
							}
							else if(n >= delay)
							{
								z.m_Hook = 1;
								aim(z, pos(w, low) - pos(w, high));
							}
							u[low].m_Direction = c.axis * lower;
							u[low].m_Hook = hold;
							if(!tick(w, path, u) || !free(w, high, g.f))
								break;
							grabbed |= core(w, high).HookedPlayer() == w.cid(low);
							if(!grabbed && n > delay + 4)
								break;
							if(!grabbed)
								continue;
							float remaining = c.farSide - c.x(pos(w, low));
							if(remaining > 32.f && n > delay + 26 && vel(w, low).x * c.axis < .2f)
								break;
							float speed = std::max(0.f, vel(w, low).x * c.axis);
							if(remaining > speed * 10.f || (threshold > 0 && remaining > 0 && n < threshold + 3))
								continue;
							threshold = n;
							reset(coast, w);
							int t = 0;
							while(t++ < 70 && !expired())
							{
								auto stay = neutral(coast);
								applyTick(coast, stay);
								++st.sim;
								if(!tee(coast, low) || !tee(coast, high) || !free(coast, high, g.f))
									break;
								if(g.here(coast, low) == c.target && free(coast, low, g.f))
								{
									Launch a{low, int(path.size()), path, copy(w)};
									++crossed;
									finish(a, c, result, 36);
									++accepted;

									break;
								}
								if(tee(coast, low)->IsGrounded() && std::abs(vel(coast, low).x) < .2f)
									break;
							}
							if(result)
								break;
							if(remaining < 0)
								break;
						}
					}
				}
				return result;
			}

			// 'base' is the world immediately BEFORE the caller's supplied tail.
			Result fromTail(World &base, const Path &tail, int effort = 1)
			{
				if(expired())
					return {};
				int length = int(tail.size());
				World w;
				// Start a few ticks before contact to allow braking, then fall back to
				// the unmodified endpoint and progressively earlier approach states.
				const int brake = std::min(4, length);
				for(int b = 0; b <= length; ++b)
				{
					const int cut = b == 0 ? brake : (b <= brake ? b - 1 : b);
					reset(w, base);
					play(w, tail, 0, length - cut);
					auto result = search(w, effort);
					if(result)
					{
						result.rewind = cut;
						auto c = detect(w, g);
						play(w, result.path);
						if(!(c.done(w, g)))
							return {};
						return result;
					}
					if(expired())
						break;
				}
				return {};
			}
		};

		inline Path solve(World &w, const Rooms::Map &g, Stat &st, double stop, bool verbose = false, int effort = 1)
		{
			return Planner{g, st, stop, verbose}.search(w, effort).path;
		}
		inline Result solveTail(World &base, const Path &tail, const Rooms::Map &g, Stat &st, double stop, bool verbose = false, int effort = 1)
		{
			return Planner{g, st, stop, verbose}.fromTail(base, tail, effort);
		}
	}

	namespace Ferry
	{
		using namespace Route;

		// Coordinates along a passage increase towards the destination, for either facing.
		struct Crossing
		{
			int source = -1, ice = -1, dest = -1, dir = 0;
			float lip = 0, width = 0, floor = 0, ceiling = 0, lane = 0;
			float x(float d) const { return lip + dir * d; }
			float at(vec2 p) const { return dir * (p.x - lip); }
			bool inLane(vec2 p) const { return p.y < ceiling - 32.f; }
			bool inTube(vec2 p) const { return p.y >= ceiling + 13.f && p.y <= floor + 2.f; }
			static Crossing detect(World &w, const Rooms::Map &r, int from, int id)
			{
				if(from < 0 || from >= (int)r.a.size() || id < 0 || id >= (int)r.a.size())
					return {};
				auto &f = r.f;
				auto &a = r.a[id];
				int len = a.rx - a.lx + 1, h = a.by - a.ty + 1;
				if(r.a[from].kind != 1 || a.kind != 2 || len < h || len < 3 || a.ty < 2 || a.by + 1 >= f.h || a.lx < 1 || a.rx + 1 >= f.w ||
					int(a.cells.size()) != len * h)
					return {};
				for(int cell : a.cells)
					if(w.Collision()->GetTileIndex(cell) == TILE_DFREEZE ||
						w.Collision()->GetFrontTileIndex(cell) == TILE_DFREEZE)
						return {};
				for(int col = a.lx; col <= a.rx; ++col)
				{
					int above = (a.ty - 1) * f.w + col;
					if(!f.wall[above] || w.Collision()->GetFrontTileIndex(above) != TILE_THROUGH_CUT ||
						r.ids[above - f.w] != from || !f.wall[(a.by + 1) * f.w + col])
						return {};
				}
				for(int d : {-1, 1})
				{
					int first = d < 0 ? a.rx : a.lx, entry = a.by * f.w + first - d, exit = entry + (len + 1) * d;
					int dest = r.ids[exit];
					if(r.ids[entry] != from || dest < 0 || dest == from || r.a[dest].kind != 1)
						continue;
					return {from, id, dest, d, f.center(entry).x + d * 16.f, len * 32.f,
						(a.by + 1) * 32.f - 15.f, a.ty * 32.f, (a.ty - 1) * 32.f - 15.f};
				}
				return {};
			}
		};

		struct Search
		{
			const Rooms::Map &rooms;
			const Field &f;
			const Crossing &c;
			Stat &st;
			double stop;
			bool verbose;
			struct Window
			{ int begin, split, end, moving; };
			Window approach{}, handoff{};
			bool expired() const { return st.sec() >= stop; }
			bool live(World &w, int i, int room) const { return rooms.here(w, i) == room && free(w, i, f); }
			bool tick(World &w, const Pair &p)
			{
				applyTick(w, p);
				++st.sim;
				for(int i : {0, 1})
				{
					if(!tee(w, i))
						return false;
					auto x = pos(w, i);
					if(!std::isfinite(x.x) || !std::isfinite(x.y))
						return false;
					int id = rooms.here(x);
					if(id != c.source && id != c.ice && id != c.dest)
						return false;
					if(tee(w, i)->m_FreezeTime)
						++st.frozen;
					if(core(w, i).HookedPlayer() == w.cid(1 - i))
						++st.catchCount;
				}
				return true;
			}
			bool advance(World &w, Path &path, Pair p)
			{
				if(!tick(w, p))
					return false;
				path.push_back(p);
				return true;
			}
			void report(const char *where, World &w, Path &path)
			{
			}
			// Find a dry approach. The queue holds joint native states, including the
			// other player's inertia, freeze timer, collisions and input counters.
			template<class Goal>
			bool walk(World &w, Path &path, int actor, int room, vec2 target, Goal done, int limit = 1300)
			{
				if(done(w))
					return true;
				auto goal = f.at(target);
				if(rooms.ids[goal] != room || !live(w, actor, room))
					return false;
				Field guide = rooms.retarget({goal}, room);
				std::vector<Edge> links(1);
				std::multiset<Node> q;
				std::unordered_map<uint64_t, int> costs;
				auto root = combined(w, actor, guide, true);
				q.insert({copy(w), 0, 0, 0, root});
				costs[root] = 0;
				World work;
				float nearest = INF;
				bool returning = rooms.here(w, 1 - actor) == c.dest && room == c.source;
				int interceptions = 0;
				while(!q.empty() && limit-- > 0 && !expired())
				{
					Node n = *q.begin();
					q.erase(q.begin());
					++st.exp;
					auto &start = *n.world;
					auto m = guide.metric(pos(start, actor));
					const auto &old = core(start, actor);
					int want = Team::sign(m.flow.x, .18f);
					auto base = neutral(start);
					auto all = PfOrdinary::Actions(capture(start, actor), *start.Collision());
					for(auto &a : all)
					{
						if(a.m_Hook && old.m_HookState == HOOK_IDLE)
						{
							if(a.m_Direction != want)
								continue;
							auto u = normalize(vec2(a.m_X, a.m_Y));
							if(dot(u, m.flow) < .42f)
								continue;
						}
						auto pair = base;
						pair[actor] = a.Input(base[actor]);
						reset(work, start);
						int dt = 0;
						bool ok = true, win = false;
						do
						{
							++dt;
							if(!tick(work, pair) || !live(work, actor, room))
							{
								ok = false;
								break;
							}
							if(returning && (core(work, actor).HookedPlayer() == work.cid(1 - actor) || rooms.here(work, 1 - actor) != c.dest))
							{
								if(core(work, actor).HookedPlayer() == work.cid(1 - actor))
									++interceptions;
								ok = false;
								break;
							}
							if(done(work))
							{
								win = true;
								break;
							}
							if(core(work, actor).m_HookState != old.m_HookState)
								break;
						} while(dt < (m.d < 64.f ? 2 : 4));
						if(!ok)
							continue;
						int t = n.t + dt;
						vec2 p = pos(work, actor);
						auto now = guide.metric(p);
						float d = distance(target, p);
						nearest = std::min(nearest, d);
						float speed = dot(vel(work, actor), now.flow);
						float rank = (d < 50.f ? d : now.d) + 1.8f * t - std::clamp(speed, -14.f, 18.f) * (now.tight ? 2.f : 4.f);
						if(!win && q.size() >= 192 && rank >= q.rbegin()->rank)
							continue;
						auto k = combined(work, actor, guide, true);
						auto found = costs.find(k);
						if(!win && found != costs.end() && found->second <= t)
							continue;
						int id = (int)links.size();
						links.push_back({n.record, t, dt, pair[actor]});
						if(win)
						{
							std::vector<Input> actions(t);
							for(int j = id; j; j = links[j].parent)
							{
								auto &e = links[j];
								std::fill_n(actions.begin() + e.t - e.hold, e.hold, e.in);
							}
							for(auto &v : actions)
							{
								auto b = neutral(w);
								b[actor] = v;
								if(!advance(w, path, b))
									return false;
							}
							return same(w, work) && done(w);
						}
						costs[k] = t;
						q.insert({copy(work), t, id, rank, k});
						if(q.size() > 192)
						{
							auto last = std::prev(q.end());
							auto cost = costs.find(last->key);
							if(cost != costs.end() && cost->second == last->t)
								costs.erase(cost);
							q.erase(last);
						}
					}
				}

				return false;
			}

			bool stage(World &w, Path &path, int rider, float setback)
			{
				vec2 takeoff(c.x(-setback), c.floor);
				auto ready = [&](World &s) {
					auto p = pos(s, rider);
					return std::abs(p.x - takeoff.x) < 20.f && std::abs(p.y - takeoff.y) < 3.f && tee(s, rider)->IsGrounded();
				};
				if(!walk(w, path, rider, c.source, takeoff, ready))
					return false;
				for(int t = 0; t < 12 && std::abs(vel(w, rider).x) > .12f; t++)
					if(!advance(w, path, neutral(w)) || !live(w, rider, c.source))
						return false;
				return true;
			}

			bool upper(World &w, Path &path, int runner)
			{
				float len = core(w, runner).m_Tuning.m_HookLength;
				float lead = std::min(len * .56f, c.width * .67f);
				vec2 target(c.x(lead), c.lane);
				auto ready = [&](World &s) {
					auto p = pos(s, runner);
					return c.inLane(p) && c.at(p) >= lead - 18.f && c.at(p) < lead + 48.f &&
					       vel(s, runner).x * c.dir > 3.f && distance(p, pos(s, 1 - runner)) < len - 10.f;
				};
				return walk(w, path, runner, c.source, target, ready);
			}

			// Search launch times and travel after actual native contact. When the
			// second rider crosses, the first is already in the destination room.
			bool pull(World &w, Path &path, int rider, bool reverse)
			{
				int runner = 1 - rider;
				int dryRoom = reverse ? c.dest : c.source;
				float vx = core(w, rider).m_Tuning.m_GroundControlSpeed;
				if(vx <= 0)
					return false;
				int runTicks = std::clamp((int)std::ceil(-c.at(pos(w, rider)) / vx), 1, 14);
				float best = -INF;
				int hooked = 0;
				World trial;
				for(int delay = 0; delay <= runTicks + 4 && !expired(); ++delay)
				{
					for(int dj : {-1, 0, -2, 2, 4, 6})
						for(int jump = 0; jump <= (reverse ? 2 : 0); ++jump)
							for(int braking : {0, 1})
							{
								if(expired())
									return false;
								++st.exp;
								reset(trial, w);
								Path segment;
								bool contact = false;
								for(int t = 0; t < 100; ++t)
								{
									auto q = neutral(trial);
									auto &u = q[runner], &v = q[rider];
									auto &a = core(trial, runner);
									v.m_Direction = c.dir;
									v.m_Jump = t == runTicks + dj;
									float advanceBy = c.at(a.m_Pos);
									u.m_Direction = c.dir;
									if(!reverse && advanceBy > c.width + 70.f + braking * 70.f)
										u.m_Direction = 0;
									if(reverse && braking && advanceBy > c.width + 85.f)
										u.m_Direction = 0;
									if(reverse && jump && t == (jump == 1 ? delay : delay + 7))
										u.m_Jump = 1;
									if(t >= delay)
									{
										if(t == delay)
										{
											vec2 ray;
											if(!visibleHook(trial, runner, pos(trial, rider), ray, 8))
												break;
											aim(u, ray);
										}
										u.m_Hook = 1;
									}
									if(!advance(trial, segment, q) || !live(trial, runner, dryRoom))
										break;
									if(a.HookedPlayer() == trial.cid(rider) && !contact)
									{
										contact = true;
										++hooked;
									}
									if(!contact && t >= delay && a.m_HookState != HOOK_FLYING)
										break;
									float x = c.at(pos(trial, rider));
									best = std::max(best, x);
									if(rooms.here(trial, rider) == c.dest && x >= c.width && contact)
									{
										path.insert(path.end(), segment.begin(), segment.end());
										reset(w, trial);
										return true;
									}
									if(t >= delay + 25 && std::abs(vel(trial, rider).x) < .15f && a.HookedPlayer() != trial.cid(rider))
										break;
								}
							}
				}

				return false;
			}

			// A held tether can bring the frozen passenger close enough for a native
			// hammer thaw. Commit the extra inputs only on actual thaw in the dry area.
			bool thaw(World &w, Path &path, int rider, int runnerRoom)
			{
				const int runner = 1 - rider;
				if(!tee(w, rider)->m_FreezeTime || !tee(w, runner)->GetWeaponGot(WEAPON_HAMMER) ||
					core(w, runner).m_HammerHitDisabled)
					return false;
				auto work = copy(w);
				Path extension;
				constexpr float reach = 2.25f * CCharacterCore::PhysicalSize();
				for(int t = 0; t < 45 && !expired(); ++t)
				{
					vec2 delta = pos(*work, rider) - pos(*work, runner);
					auto p = neutral(*work);
					auto &u = p[runner];
					if(!switchTo(*work, runner, WEAPON_HAMMER, u))
						return false;
					bool swing = length(delta) < reach && !tee(*work, runner)->GetReloadTimer() &&
						     core(*work, runner).m_ActiveWeapon == WEAPON_HAMMER;
					if(swing)
					{
						aim(u, delta);
						u.m_Fire = cycle(u.m_Fire, true);
					}
					else
						u.m_Hook = core(*work, runner).HookedPlayer() == work->cid(rider);
					if(!advance(*work, extension, p) || rooms.here(*work, rider) != c.dest || !live(*work, runner, runnerRoom))
						return false;
					if(swing && live(*work, rider, c.dest) && core(*work, runner).m_ActiveWeapon == WEAPON_HAMMER &&
						tee(*work, runner)->GetAttackTick() == work->GameTick() - 1)
					{
						if(!advance(*work, extension, neutral(*work)) || !live(*work, rider, c.dest) || !live(*work, runner, runnerRoom))
							return false;

						reset(w, *work);
						path.insert(path.end(), extension.begin(), extension.end());
						return true;
					}
					if(!tee(*work, rider)->m_FreezeTime || swing)
						return false;
				}
				return false;
			}

			bool pair(World &w, int first, Path &path)
			{
				int helper = 1 - first;
				if(!stage(w, path, first, 52.f))
					return false;
				approach = {0, int(path.size()), 0, helper};
				report("rider ready", w, path);
				if(!upper(w, path, helper))
					return false;
				approach.end = int(path.size());
				report("runner ready", w, path);
				if(!pull(w, path, first, false))
					return false;
				report("first across", w, path);
				thaw(w, path, first, c.source);
				handoff = {int(path.size()), 0, 0, first};
				if(!stage(w, path, helper, 23.f))
					return false;
				report("second ready", w, path);
				for(int remaining = tee(w, first)->m_FreezeTime; !available(w, first); --remaining)
				{
					if(expired() || remaining <= 0 || !advance(w, path, neutral(w)) || rooms.here(w, first) != c.dest)
						return false;
				}
				handoff.split = int(path.size());
				report("first thaw", w, path);
				vec2 target(c.x(c.width + 20), c.floor - 44);
				auto reach = [&](World &s) {
					auto p = pos(s, first);
					float delta = c.at(p) - c.width;
					return delta >= 0 && delta < 48 && c.inTube(p) && distance(p, pos(s, helper)) < core(s, first).m_Tuning.m_HookLength + CCharacterCore::PhysicalSize();
				};
				if(!walk(w, path, first, c.dest, target, reach))
					return false;
				handoff.end = int(path.size());
				report("return grip", w, path);
				if(!pull(w, path, helper, true))
					return false;
				report("second across", w, path);
				thaw(w, path, helper, c.dest);
				for(int remaining = tee(w, helper)->m_FreezeTime; !live(w, helper, c.dest); --remaining)
				{
					if(expired() || remaining <= 0 || !advance(w, path, neutral(w)) || rooms.here(w, helper) != c.dest)
						return false;
				}
				return live(w, first, c.dest);
			}

			bool replay(World &w, const Path &path)
			{
				int crossed = 0, grabbed = 0;
				int original[] = {mask(w, 0), mask(w, 1)};
				for(auto &p : path)
				{
					bool fired[2] = {press(tee(w, 0)->GetLatestInput(), p[0]), press(tee(w, 1)->GetLatestInput(), p[1])};
					if(!tick(w, p))
						return false;
					for(int i : {0, 1})
					{
						if(mask(w, i) != original[i])
							return false;
						if(fired[i] && (core(w, i).m_ActiveWeapon != WEAPON_HAMMER || tee(w, i)->GetAttackTick() != w.GameTick() - 1))
							return false;
						if(rooms.here(w, i) == c.ice)
							crossed |= 1 << i;
						if(core(w, i).HookedPlayer() == w.cid(1 - i))
							grabbed |= 1 << i;
					}
				}
				if(crossed != 3 || grabbed != 3 || !live(w, 0, c.dest) || !live(w, 1, c.dest))
					return false;
				auto coast = copy(w);
				for(int t = 0; t < 10; t++)
					if(!tick(*coast, neutral(*coast)) || !live(*coast, 0, c.dest) || !live(*coast, 1, c.dest))
						return false;
				return true;
			}

			// During two adjacent approach legs each tee moves in only one leg. Shift
			// its commands into the other's idle time, then test both in the same world.
			// Process the later window first so the earlier offsets stay valid.
			void overlap(World &src, World &endpoint, Path &path, const Window &window)
			{
				int n = std::min(window.split - window.begin, window.end - window.split);
				World work;
				for(int shift = n; shift > 0 && !expired(); shift -= std::min(shift, 4))
				{
					Path candidate = path;
					for(int t = window.split; t < window.end; ++t)
						candidate[t - shift][window.moving] = path[t][window.moving];
					candidate.erase(candidate.begin() + window.end - shift, candidate.begin() + window.end);
					reset(work, src);
					if(!replay(work, candidate))
						continue;
					if(distance(pos(work, 0), pos(endpoint, 0)) > 32.f || distance(pos(work, 1), pos(endpoint, 1)) > 32.f)
						continue;

					path.swap(candidate);
					return;
				}
			}
		};

		// stop is an absolute deadline relative to st.start. Returned commands start
		// at src.GameTick()+1. The caller owns src, including both players' counters.
		inline Path plan(World &src, const Rooms::Map &rooms, Stat &st, double stop, int ice = -1, bool verbose = false)
		{
			if(!tee(src, 0) || !tee(src, 1) || st.sec() >= stop)
				return {};
			for(int i : {0, 1})
			{
				auto &a = core(src, i);
				if(a.m_Solo || a.m_HookHitDisabled || a.m_DeepFrozen || !std::isfinite(a.m_Pos.x) || !std::isfinite(a.m_Pos.y))
					return {};
			}
			int from = rooms.here(src, 0);
			if(from < 0 || rooms.here(src, 1) != from)
				return {};
			auto options = ice < 0 ? rooms.shortcuts(from) : std::vector<int>{ice};
			for(int id : options)
			{
				Crossing c = Crossing::detect(src, rooms, from, id);
				if(c.ice < 0)
					continue;
				Search search{rooms, rooms.f, c, st, stop, verbose};
				auto cost = [&](int i) { return distance(pos(src, i), vec2(c.x(-48), c.floor)); };
				int preferred = cost(0) <= cost(1) ? 0 : 1;
				for(int actor : {preferred, 1 - preferred})
				{
					if(search.expired())
						return {};
					auto work = copy(src);
					Path out;

					if(!search.pair(*work, actor, out))
						continue;
					auto verify = copy(src);
					if(!search.replay(*verify, out) || !same(*verify, *work))
						continue;
					search.overlap(src, *verify, out, search.handoff);
					search.overlap(src, *verify, out, search.approach);
					return out;
				}
			}
			return {};
		}
	}

	namespace Switchback
	{
		using namespace Rooms;

		// All positions are tile centers, in pixels. The side entry feeds a narrow lower shaft.
		struct Gate
		{
			int source = -1, ice = -1, target = -1;
			int in = 0, out = 0;
			vec2 mouth{}, exit{}, shaft{};
			bool side() const { return in != 0; }
			static Gate detect(const Map &g, int source, World &w)
			{
				if(source < 0 || source >= (int)g.a.size())
					return {};
				const auto &f = g.f;
				for(int ice : g.shortcuts(source))
				{
					auto &r = g.a[ice];
					const auto &entrances = r.neighbors.at(source);
					int step = entrances.front().from - entrances.front().to;
					if(step != 1 && step != -1 && step != f.w)
						continue;
					for(auto &[target, exits] : r.neighbors)
					{
						if(g.a[target].kind != 1 || target == source)
							continue;
						Gate z;
						z.source = source;
						z.ice = ice;
						z.target = target;
						z.in = step == f.w ? 0 : step;
						int count = 0, cuts = 0;
						for(auto e : entrances)
							z.mouth += f.center(e.from);
						z.mouth /= (float)entrances.size();
						for(auto e : exits)
						{
							int d = e.to - e.from;
							if(std::abs(d) == 1)
							{
								z.out = d;
								z.exit += f.center(e.from);
								++count;
							}
							else if(d == f.w)
								z.shaft = f.center(e.to);
						}
						if(!count || !z.out)
							continue;
						z.exit /= (float)count;
						for(int k : r.cells)
							for(int dk : {-f.w, f.w})
							{
								int j = k + dk;
								if(j >= 0 && j < (int)g.ids.size() && w.Collision()->GetFrontTileIndex(j) == TILE_THROUGH_CUT)
									++cuts;
							}
						if(!cuts || z.exit.y < z.mouth.y || (z.side() && z.shaft.y == 0))
							continue;
						return z;
					}
				}
				return {};
			}
		};

		struct Solver
		{
			const Map &g;
			Stat &st;
			double deadline;
			bool verbose = false;
			bool tick(World &w, Path &p, Pair a) const
			{
				if(st.sec() >= deadline)
					return false;
				applyTick(w, a);
				++st.sim;
				p.push_back(a);
				for(int i : {0, 1})
				{
					if(!tee(w, i))
						return false;
					vec2 at = pos(w, i);
					if(!std::isfinite(at.x) || !std::isfinite(at.y) || g.here(at) < 0 || g.f.tele[g.f.at(at)])
						return false;
					if(!available(w, i))
						++st.frozen;
					if(core(w, i).HookedPlayer() == w.cid(1 - i))
						++st.catchCount;
				}
				return true;
			}
			bool there(World &w, int i, int target) const { return g.here(w, i) == target && available(w, i); }
			static int walk(World &w, int i, float tx)
			{
				float dx = tx - pos(w, i).x;
				float vx = vel(w, i).x;
				return sign(dx - vx * (tee(w, i)->IsGrounded() ? 1.9f : 2.f), 6.f);
			}
			static void hook(World &w, int helper, Input &u)
			{
				const auto &c = core(w, helper);
				if(c.HookedPlayer() >= 0 || c.m_HookState == HOOK_FLYING)
				{
					u.m_Hook = 1;
					return;
				}
				if(c.m_HookState != HOOK_IDLE)
					return;
				vec2 ray{};
				if(visibleHook(w, helper, pos(w, 1 - helper), ray, 12))
				{
					u.m_Hook = 1;
					aim(u, ray);
				}
			}
			bool sideLead(World &w, Path &p, const Gate &gate, int i, int jump, int delay, int assist)
			{
				int j = 1 - i, entry = -1, last = -1;
				bool caught = false, released = false;
				++st.exp;
				for(int t = 0; t < 180; t++)
				{
					vec2 prev = pos(w, i);
					auto a = neutral(w);
					if(available(w, i))
					{
						a[i].m_Jump = t == jump;
						a[i].m_Direction = gate.in;
					}
					if(g.here(w, i) == gate.ice && entry < 0)
						entry = t;
					if((prev.x - gate.shaft.x) * gate.in <= 2 && prev.y > gate.shaft.y - 50)
						released = true;
					if(!released)
					{
						a[j].m_Direction = assist;
						if(entry >= 0 && t >= entry + delay)
							hook(w, j, a[j]);
					}
					if(!tick(w, p, a) || !there(w, j, gate.source))
						return false;
					if(there(w, i, gate.target))
						return true;
					if(core(w, j).HookedPlayer() == w.cid(i))
						caught = true;
					if(t > 95 && entry < 0)
						return false;
					if(entry >= 0 && t > entry + delay + 6 && !caught)
						return false;
					if(pos(w, i) != prev)
						last = t;
					if(t > last + 10 && entry >= 0 && !released)
						return false;
				}
				return false;
			}
			bool follower(World &w, Path &p, const Gate &gate, int i, int jump, int offset, int shift, int retreat = 0)
			{
				int j = 1 - i, entry = -1, last = -1;
				bool caught = false;
				++st.exp;
				float dest = gate.exit.x + gate.out * offset;
				for(int t = 0; t < 210; t++)
				{
					vec2 prev = pos(w, i);
					auto a = neutral(w);
					if(g.here(w, i) == gate.ice && entry < 0)
						entry = t;
					if(available(w, i))
					{
						a[i].m_Jump = t == jump;
						a[i].m_Direction = gate.side() ? gate.in : walk(w, i, gate.mouth.x + gate.out * 16);
					}
					// Extending the tether after the catch keeps pulling a grounded partner.
					a[j].m_Direction = walk(w, j, dest + (caught ? gate.out * retreat : 0));
					if(entry >= 0 && t >= entry + shift)
						hook(w, j, a[j]);
					if(!tick(w, p, a) || !there(w, j, gate.target))
						return false;
					if(there(w, i, gate.target))
						return true;
					if(core(w, j).HookedPlayer() == w.cid(i))
						caught = true;
					if(t > 100 && entry < 0)
						return false;
					if(entry >= 0 && t > entry + 60 && !caught)
						return false;
					if(pos(w, i) != prev)
						last = t;
					if(t > last + 40 && entry >= 0 && !caught)
						return false;
				}
				return false;
			}
			Path launch(World &origin, const Gate &gate, int i)
			{
				Path p, q;
				World trial, second;
				for(int jump : {0, 12, 6, 18, 3, 9, 16, 22, 26, 30, 36, 40, 48})
					for(int assist : {0, -gate.in})
						for(int delay : {1, 0, 2, 3, 4, 5, 6, 7, 8})
						{
							if(st.sec() >= deadline)
								return {};
							p.clear();
							reset(trial, origin);
							if(!sideLead(trial, p, gate, i, jump, delay, assist))
								continue;

							for(int jmp : {0, 6, 12, 20, 4, 16, 24})
								for(int offset : {144, 96, 176, 128, 64, 192})
									for(int shift : {0, 10, 20})
									{
										if(st.sec() >= deadline)
											return {};
										q.clear();
										reset(second, trial);
										if(!follower(second, q, gate, 1 - i, jmp, offset, shift))
											continue;

										p.insert(p.end(), q.begin(), q.end());
										return p;
									}
							break;
						}
				return {};
			}
			// A jump immediately beside the gate hits its lip on ascent. Make space for
			// the arc and for the hooker before retrying from the floor of the lobby.
			bool runup(World &w, Path &p, const Gate &gate, int i, int jumpAt = -1, int jumpMask = 0)
			{
				++st.exp;
				for(int t = 0; t < 180; t++)
				{
					bool ok = true;
					auto a = neutral(w);
					for(int k : {i, 1 - i})
					{
						float tx = gate.mouth.x - gate.in * (k == i ? 160.f : 224.f);
						a[k].m_Direction = walk(w, k, tx);
						if(t == jumpAt && (jumpMask & (1 << k)))
							a[k].m_Jump = 1;
						if(!tee(w, k)->IsGrounded() || std::abs(pos(w, k).x - tx) > 12 || std::abs(vel(w, k).x) > 3)
							ok = false;
					}
					if(ok)
						return true;
					if(!tick(w, p, a) || !there(w, 0, gate.source) || !there(w, 1, gate.source))
						return false;
				}
				return false;
			}
			Path cross(World &origin, const Gate &gate)
			{
				int i = (pos(origin, 1).x - pos(origin, 0).x) * gate.in > 0;
				if((pos(origin, i).x - gate.mouth.x) * (-gate.in) > 100 && pos(origin, i).y > gate.mouth.y - 148)
				{
					auto direct = launch(origin, gate, i);
					if(!direct.empty())
						return direct;
				}
				if(st.sec() >= deadline)
					return {};
				Path p;
				World w;
				reset(w, origin);
				if(!runup(w, p, gate, i))
				{
					// A side pit can interrupt the approach before the freeze timer starts.
					// Jump just before the measured contact, keeping the other tee on course.
					if(st.sec() >= deadline || !tee(w, 0) || !tee(w, 1))
						return {};
					int risk = 0;
					for(int k : {0, 1})
						if(g.f.ice[g.f.at(pos(w, k))])
							risk |= 1 << k;
					if(!risk)
						return {};
					const int jumpAt = std::max(0, (int)p.size() - 8);
					p.clear();
					reset(w, origin);
					if(!runup(w, p, gate, i, jumpAt, risk))
						return {};
				}

				auto q = launch(w, gate, i);
				if(q.empty())
					return {};
				p.insert(p.end(), q.begin(), q.end());
				return p;
			}
			// Stage above the opening. If the source also includes a lower lobby, climb its shaft first.
			bool stage(World &w, Path &p, const Gate &z, int i, int stagger, int doubleTime)
			{
				int started[2] = {-1, -1};
				++st.exp;
				const float floor = z.mouth.y - 31.f;
				for(int t = 0; t < 215; ++t)
				{
					auto a = neutral(w);
					bool ok = true;
					for(int k : {i, 1 - i})
					{
						auto cur = pos(w, k);
						float tx = z.mouth.x + z.out * (i == k ? 94.f : 177.f);
						if(cur.y > floor + 10 && t < (k == i ? 0 : stagger))
						{
							ok = false;
							continue;
						}
						a[k].m_Direction = walk(w, k, tx);
						if(tee(w, k)->IsGrounded() && cur.y > floor + 8)
						{
							a[k].m_Jump = 1;
							started[k] = t;
						}
						else if(started[k] >= 0 && t == started[k] + doubleTime && cur.y > floor - 25)
							a[k].m_Jump = 1;
						if(std::abs(cur.x - tx) > 15 || std::abs(cur.y - floor) > 6 || std::abs(vel(w, k).x) > 3)
							ok = false;
					}
					if(ok)
						return true;
					if(!tick(w, p, a) || !there(w, 0, z.source) || !there(w, 1, z.source))
						return false;
				}
				return false;
			}
			bool leadDown(World &w, Path &p, const Gate &z, int i, int delay, int reach, int advance)
			{
				int j = 1 - i, entered = -1, grab = -1, last = -1;
				bool released = false;
				++st.exp;
				for(int t = 0; t < 145; t++)
				{
					auto a = neutral(w);
					vec2 prev = pos(w, i);
					if(g.here(w, i) == z.ice && entered < 0)
						entered = t;
					if(available(w, i))
						a[i].m_Direction = walk(w, i, z.mouth.x + z.out * 16);
					if(!released)
					{
						float dest = grab < 0 ? z.mouth.x + z.out * reach : z.exit.x + z.out * advance;
						a[j].m_Direction = walk(w, j, dest);
						if(entered >= 0 && t >= entered + delay)
							hook(w, j, a[j]);
						if((prev.x - z.exit.x) * z.out > -30 && vel(w, i).x * z.out > 5)
							released = true;
					}
					if(!tick(w, p, a) || !there(w, j, z.source))
						return false;
					if(there(w, i, z.target))
						return true;
					if(core(w, j).HookedPlayer() == w.cid(i) && grab < 0)
						grab = t;
					if(t > 40 && entered < 0)
						return false;
					if(entered >= 0 && t > entered + delay + 8 && grab < 0)
						return false;
					if(prev != pos(w, i))
						last = t;
					if(grab >= 0 && t > last + 12)
						return false;
				}
				return false;
			}
			Path down(World &origin, const Gate &z)
			{
				Path p, q, r;
				World staged, one, two;
				int i = (pos(origin, 1).x - pos(origin, 0).x) * z.out < 0;
				bool ok = false;
				for(int delay : {10, 20, 34, 48, 0, 5, 12})
				{
					for(int dbl : {19, 14, 23})
					{
						if(st.sec() >= deadline)
							return {};
						p.clear();
						reset(staged, origin);
						if(stage(staged, p, z, i, delay, dbl))
						{
							ok = true;
							break;
						}
					}
					if(ok)
						break;
				}
				if(!ok)
					return {};

				for(int delay : {13, 16, 20, 24, 10, 6, 0, 4, 8, 12, 14, 15, 18, 22, 28})
					for(int reach : {136, 100, 80, 165, 195, 215})
						for(int advance : {64, 0, 112, 32, 150})
						{
							if(st.sec() >= deadline)
								return {};
							q.clear();
							reset(one, staged);
							if(!leadDown(one, q, z, i, delay, reach, advance))
								continue;

							for(int offset : {96, 72, 48, 128, 160, 32})
								for(int shift : {0, 6, 10, 15, 20, 24})
									for(int retreat : {148, 0})
									{
										if(st.sec() >= deadline)
											return {};
										r.clear();
										reset(two, one);
										if(!follower(two, r, z, 1 - i, -1, offset, shift, retreat))
											continue;

										p.insert(p.end(), q.begin(), q.end());
										p.insert(p.end(), r.begin(), r.end());
										return p;
									}
							break;
						}
				return {};
			}
		};
		// Returns one complete transition with both players unfrozen. The caller owns
		// playback. Deadline is an absolute number of seconds on st.sec().
		inline Path solve(World &world, const Map &g, Stat &st, double deadline, bool verbose = false)
		{
			if(!(st.sec() < deadline) || !tee(world, 0) || !tee(world, 1))
				return {};
			int id = g.here(world, 0);
			if(id < 0 || id != g.here(world, 1) || g.a[id].kind != 1)
				return {};
			auto z = Gate::detect(g, id, world);
			if(z.source < 0)
				return {};
			Solver solver{g, st, deadline, verbose};
			return z.side() ? solver.cross(world, z) : solver.down(world, z);
		}
	}

	// Local skill for a six-tile freeze shaft with a two-tile left pocket.
	// Accept a complete running world. Return only the additional CID-ordered inputs.
	namespace Tall
	{
		using namespace Duo;

		struct Shaft
		{
			// Pixel coordinates of the right boundary and lower floor.
			int x = 0, floor = 0;
			int left() const { return x - 8 * 32 + 14; }
			int base() const { return floor - 15; }
			int shelf() const { return base() - 6 * 32; }
			int exit() const { return base() - 23 * 32; }

			bool find(World &world)
			{
				const auto &c = *world.Collision();
				const int w = c.GetWidth(), h = c.GetHeight();
				auto tile = [&](int i, int j) { return c.GetTileIndex(j * w + i); };
				const vec2 p = pos(world, 0);
				const int col = round_to_int(p.x) / 32, row = round_to_int(p.y) / 32;
				for(int j = std::max(row + 1, 29); j <= std::min(h - 1, row + 6); j++)
					for(int i = std::max(9, col - 12); i <= std::min(col + 1, w - 13); i++)
					{
						if(tile(i - 1, j) != TILE_NOHOOK || tile(i, j) != TILE_SOLID ||
							tile(i - 1, j - 23) != TILE_UNFREEZE || tile(i, j - 1) != 0)
							continue;
						bool fits = true;
						for(int k = i - 6; k < i; ++k)
							fits &= tile(k, j - 1) == TILE_FREEZE && tile(k, j - 5) == TILE_FREEZE &&
								tile(k, j - 22) == TILE_FREEZE && tile(k, j - 23) == TILE_UNFREEZE;
						for(int k : {i - 8, i - 7})
						{
							fits &= tile(k, j - 6) == TILE_SOLID && tile(k, j - 22) == TILE_SOLID;
							for(int y = j - 21; y < j - 6; ++y)
								fits &= tile(k, y) == 0 && tile(i - 9, y) == TILE_SOLID;
						}
						for(int k = i; k < i + 7; ++k)
							fits &= tile(k, j) == TILE_SOLID && tile(k, j - 24) == 0 &&
								(tile(k, j - 23) == TILE_SOLID || tile(k, j - 23) == TILE_NOHOOK);
						if(fits)
						{
							x = i * 32;
							floor = j * 32;
							return true;
						}
					}
				return false;
			}
		};

		struct Stats
		{
			int lead = -1, launch = -1, catchTick = -1, rescue = -1, rise = -1, delay = -1;
			int rollouts = 0, ticks = 0, hits = 0, pockets = 0, grabs = 0, thaws = 0;
			bool airborne = false;
			const char *stage = "shaft";
		};

		inline bool clear(World &w, int i)
		{
			return tee(w, i)->m_FreezeTime == 0 && !core(w, i).m_IsInFreeze;
		}

		inline bool eligible(World &w, const Shaft &shaft)
		{
			if(!w.Teams()->CanCollide(w.cid(0), w.cid(1)) || !w.Teams()->CanKeepHook(w.cid(0), w.cid(1)))
				return false;
			for(int i : {0, 1})
			{
				const auto &c = core(w, i);
				if(!clear(w, i) || c.m_Solo || c.m_CollisionDisabled || c.m_HookHitDisabled ||
					c.m_HammerHitDisabled || c.m_Jumps < 2 || !(mask(w, i) & (1 << WEAPON_HAMMER)) ||
					c.m_Pos.x < shaft.x - 10 || c.m_Pos.x >= shaft.x + 12 * 32 + 14 ||
					c.m_Pos.y > shaft.base() || c.m_Pos.y < shaft.base() - 142)
					return false;
			}
			return true;
		}

		inline void hammer(World &w, int i, Input &v, vec2 dir)
		{
			aim(v, dir);
			v.m_Fire = cycle(tee(w, i)->GetLatestInput().m_Fire, true);
		}

		inline void selectHammer(World &w, Pair &pair)
		{
			for(int i : {0, 1})
				if(!tee(w, i)->GetReloadTimer())
					switchTo(w, i, WEAPON_HAMMER, pair[i]);
		}

		inline bool onExit(World &w, const Shaft &s)
		{
			for(int i : {0, 1})
				if(!clear(w, i) || pos(w, i).x < s.x + 16 || pos(w, i).y != s.exit() ||
					!tee(w, i)->IsGrounded() || core(w, i).m_HookState != HOOK_IDLE)
					return false;
			return true;
		}

		inline void advance(World &w, Path &p, const Pair &pair, Stats &stats)
		{
			applyTick(w, pair);
			p.push_back(pair);
			++stats.ticks;
		}

		// The horizontal approach can start with either tee in front. Try synchronizing
		// accelerations before increasing the run-up in small steps. All candidates
		// include both characters, even while one of them is waiting or frozen.
		struct Run
		{
			int back = 0, brake = 0, lag = 0;
			int direction(int k, bool lead) const
			{
				if(k < back)
					return 1;
				return k < back + brake + (lead ? std::max(0, lag) : std::max(0, -lag)) ? 0 : -1;
			}
		};

		inline bool grounded(World &w, int i, int y)
		{
			return pos(w, i).y == y && tee(w, i)->IsGrounded();
		}

		inline bool atWall(World &w, const Shaft &s, int a)
		{
			return grounded(w, a, s.shelf()) && pos(w, a).x == s.left() && std::abs(vel(w, a).x) < .1f;
		}

		inline bool takeoff(World &w, const Shaft &s, int i)
		{
			const float x = pos(w, i).x - s.x;
			return x >= -9 && x <= 7 && grounded(w, i, s.base()) && clear(w, i) &&
			       vel(w, i).x <= -8 && vel(w, i).x >= -11 && !(core(w, i).m_Jumped & 1);
		}

		// Choose the run that gets the first tee over the lip and onto a real floor.
		// The second tee stays outside the field with full control and room to turn.
		inline bool first(World &root, World &out, const Shaft &s, int a, Path &p, Stats &st)
		{
			const int b = 1 - a;
			const int lag = round_to_int((pos(root, b).x - pos(root, a).x - 44) / 10.f);
			// Ground friction stops an incoming tee faster than reversing direction.
			// Keep direct takeoffs available when the second tee is already in range.
			const int coast = pos(root, a).x - s.x < 22 && vel(root, a).x < -4 ? 2 : 0;
			Path v;
			v.reserve(200);
			for(int back : {0, 2, 4, 5, 6, 8, 10})
				for(int brake : {0, 1, 3, 6})
					for(int off : {0, 1, -1, 2, -2, 3, -3, 4, -4, 6, -6})
					{
						++st.rollouts;
						reset(out, root);
						v.clear();
						const Run run{back, brake, lag + off};
						for(int k = 0; k < 80; ++k)
						{
							if(!clear(out, a) || !clear(out, b) || pos(out, a).y > s.base() || pos(out, b).y > s.base())
								break;
							auto pair = neutral(out);
							selectHammer(out, pair);
							const int turn = k - (back ? coast : 0);
							if(turn >= 0)
							{
								pair[a].m_Direction = run.direction(turn, true);
								pair[b].m_Direction = run.direction(turn, false);
							}
							const float gap = pos(out, b).x - pos(out, a).x;
							if(takeoff(out, s, a) && grounded(out, b, s.base()) && gap >= 35 && gap <= 56 &&
								core(out, b).m_ActiveWeapon == WEAPON_HAMMER && !tee(out, b)->GetReloadTimer())
							{
								pair[a].m_Direction = pair[b].m_Direction = -1;
								pair[a].m_Jump = 1;
								advance(out, v, pair, st);
								const int launch = int(v.size());
								pair = neutral(out);
								pair[a].m_Direction = -1;
								hammer(out, b, pair[b], pos(out, a) - pos(out, b));
								advance(out, v, pair, st);
								if(vel(out, a).y > -18 || tee(out, b)->GetReloadTimer() == 0)
									break;
								++st.hits;
								for(int j = 0; j < 131; ++j)
								{
									if(!clear(out, b) || !grounded(out, b, s.base()) || pos(out, a).y >= s.base())
										break;
									if(atWall(out, s, a) && tee(out, a)->m_FreezeTime <= 44 &&
										std::abs(vel(out, b).x) < .01f)
									{
										++st.pockets;
										st.launch = launch;
										p = v;
										return true;
									}
									advance(out, v, neutral(out), st);
								}
								break;
							}
							advance(out, v, pair, st);
						}
					}
			return false;
		}

		// Select a second run-up on the native world. The first player's remaining
		// thaw time overlaps this entire search for a launch at x = edge + 1.
		inline bool secondRun(World &root, World &scratch, const Shaft &s, int b, Path &approach, Stats &st)
		{
			int best = 100000;
			Path trial;
			trial.reserve(48);
			for(int back : {4, 0, 1, 2, 3, 5, 6, 7, 8, 9, 10})
				for(int brake : {2, 0, 1, 3, 4, 5, 6, 7, 8})
				{
					++st.rollouts;
					reset(scratch, root);
					trial.clear();
					Run run{back, brake};
					for(int k = 0; k < 40; ++k)
					{
						if(!clear(scratch, b) || !grounded(scratch, b, s.base()))
							break;
						if(takeoff(scratch, s, b))
						{
							int score = std::abs(int(pos(scratch, b).x) - s.x - 1) * 8 +
								    round_to_int(std::abs(vel(scratch, b).x + 10) * 30);
							if(score < best)
							{
								approach = trial;
								best = score;
								if(best == 0)
									return true;
							}
						}
						auto v = neutral(scratch);
						v[b].m_Direction = run.direction(k, false);
						advance(scratch, trial, v, st);
					}
				}
			return best < 64;
		}

		inline bool pull(World &root, World &w, const Shaft &s, int a, Path &p, Stats &st)
		{
			const int b = 1 - a;
			Path run;
			if(!secondRun(root, w, s, b, run, st))
				return false;
			const int beforeJump = std::max(int(run.size()), tee(root, a)->m_FreezeTime + 4);
			const int off = beforeJump - int(run.size());
			auto staged = copy(root);
			for(int k = 0; k < beforeJump - 3; ++k)
			{
				auto v = neutral(*staged);
				selectHammer(*staged, v);
				if(k >= off)
					v[b].m_Direction = run[k - off][b].m_Direction;
				advance(*staged, p, v, st);
			}
			if(!atWall(*staged, s, a) || !clear(*staged, a))
				return false;
			st.stage = "pull";
			Path trial;
			trial.reserve(85);
			for(int startHook : {1, 0, 2})
				for(int release : {19, 17, 21})
					for(int hit : {24, 23, 22, 21, 25, 20, 26})
					{
						++st.rollouts;
						reset(w, *staged);
						trial.clear();
						int grabTick = -1;
						for(int k = -3; k <= hit; ++k)
						{
							auto v = neutral(w);
							v[a].m_Direction = k < hit + 1 ? -1 : 0;
							v[a].m_Jump = k == -3;
							v[a].m_Hook = k >= startHook && k < release;
							if(v[a].m_Hook)
								aim(v[a], vec2(184, 209));
							if(k == hit)
							{
								if(tee(w, b)->m_FreezeTime <= 0 || distance(pos(w, a), pos(w, b)) > 62)
									break;
								hammer(w, a, v[a], pos(w, b) - pos(w, a));
							}
							if(k < 0)
								v[b].m_Direction = beforeJump + k >= off ? run[beforeJump + k - off][b].m_Direction : 0;
							else if(k <= 2)
								v[b].m_Direction = -1;
							else if(k == hit)
								v[b].m_Direction = 1;
							v[b].m_Jump = k == 0;
							advance(w, trial, v, st);
							if(core(w, a).HookedPlayer() == w.cid(b) && grabTick < 0)
							{
								grabTick = int(p.size() + trial.size());
								++st.grabs;
							}
							if((k >= 7 && grabTick < 0) || !clear(w, a) || (k >= hit && !clear(w, b)))
								break;
							if(k == hit && pos(w, b).x < s.x - 192 && tee(w, a)->GetReloadTimer() > 0)
							{
								++st.thaws;
								st.catchTick = grabTick;
								p.insert(p.end(), trial.begin(), trial.end());
								st.rescue = int(p.size());
								return true;
							}
						}
					}
			return false;
		}

		// Relative to the turn below the lip. The first ceiling grab provides lift,
		// the air jump crosses the freeze, the second grab clears the upper floor.
		inline void exitInput(Input &v, int t, bool front)
		{
			v.m_Direction = t < 18 || (t >= 24 && t < (front ? 73 : 63));
			v.m_Jump = t == 8;
			v.m_Hook = t < 3 || (t >= 24 && t < 34);
		}

		inline bool stable(World &w, const Shaft &s)
		{
			return onExit(w, s) && std::max(std::abs(vel(w, 0).x), std::abs(vel(w, 1).x)) < .1f;
		}

		inline bool rise(World &root, World &w, const Shaft &s, int a, Path &p, Stats &st)
		{
			const int b = 1 - a;
			Path trial;
			trial.reserve(190);
			// Separate the two hook lines while the leading tee is above the other.
			// Measure the turn on each native trajectory, including CID-order effects.
			for(int side : {6, 7})
				for(int height : {268, 275, 258})
				{
					++st.rollouts;
					reset(w, root);
					trial.clear();
					int turn[2] = {-1, -1};
					for(int k = 0; k < 115; ++k)
					{
						auto pair = neutral(w);
						for(int i : {a, b})
						{
							if(turn[i] < 0 && pos(w, i).y <= s.exit() + height && vel(w, i).y < 0)
								turn[i] = k;
							if(turn[i] >= 0)
								exitInput(pair[i], k - turn[i], i == a);
							else
							{
								pair[i].m_Hook = i == a || k > side;
								if(i == b)
									pair[i].m_Direction = k < side ? 1 : k < side + 15 ? -1 :
															     0;
							}
						}
						advance(w, trial, pair, st);
						if(core(w, b).HookedPlayer() == w.cid(a) || core(w, a).HookedPlayer() == w.cid(b) ||
							(k > 36 && (turn[a] < 0 || turn[b] < 0)) || (k > 58 && (!clear(w, a) || !clear(w, b))))
							break;
						if(k > 70 && stable(w, s))
						{
							st.rise = int(p.size()) + 1;
							st.airborne = true;
							st.delay = side + 1;
							p.insert(p.end(), trial.begin(), trial.end());
							return true;
						}
					}
				}
			// A missed airborne catch can still be recovered from a settled shelf.
			reset(w, root);
			for(int k = 0; k < 54; ++k)
			{
				if(!clear(w, a) || !clear(w, b))
					return false;
				if(atWall(w, s, a) && grounded(w, b, s.shelf()) && pos(w, b).x >= s.left() + 34 &&
					pos(w, b).x <= s.x - 185 && std::abs(vel(w, b).x) < .15f)
				{
					auto settled = copy(w);
					for(int delay : {18, 20, 24, 30})
					{
						++st.rollouts;
						reset(w, *settled);
						trial.clear();
						for(int j = 0; j < delay + 119; ++j)
						{
							auto pair = neutral(w);
							for(int i : {a, b})
							{
								const int t = j - (i == a ? 0 : delay);
								if(t >= 26)
									exitInput(pair[i], t - 26, i == a);
								else
								{
									pair[i].m_Direction = t >= -8 && t < 0 ? -1 : 0;
									pair[i].m_Jump = t == 0;
									pair[i].m_Hook = t >= 14;
								}
							}
							advance(w, trial, pair, st);
							if(j >= delay + 89 && stable(w, s))
							{
								st.rise = int(p.size()) + 1;
								st.delay = delay;
								p.insert(p.end(), trial.begin(), trial.end());
								return true;
							}
						}
					}
					return false;
				}
				advance(w, p, neutral(w), st);
			}
			return false;
		}

		inline bool replay(World &root, World &expected, const Path &p, const Shaft &s)
		{
			auto w = copy(root);
			for(const auto &v : p)
			{
				const vec2 before[] = {pos(*w, 0), pos(*w, 1)};
				applyTick(*w, v);
				for(int i : {0, 1})
					if(!tee(*w, i) || !std::isfinite(pos(*w, i).x) || !std::isfinite(pos(*w, i).y) ||
						distance(before[i], pos(*w, i)) > 48 || pos(*w, i).y > s.base() || pos(*w, i).y < s.exit() - 150)
						return false;
			}
			if(expected.GameTick() != w->GameTick() || !onExit(*w, s))
				return false;
			for(int i : {0, 1})
				if(pos(*w, i) != pos(expected, i) || vel(*w, i) != vel(expected, i) || mask(*w, i) != mask(expected, i) ||
					core(*w, i).m_ActiveWeapon != core(expected, i).m_ActiveWeapon ||
					tee(*w, i)->GetAttackTick() != tee(expected, i)->GetAttackTick())
					return false;
			for(int k = 0; k < 12; ++k)
			{
				applyTick(*w, neutral(*w));
				if(!onExit(*w, s) || pos(*w, 0) != pos(expected, 0) || pos(*w, 1) != pos(expected, 1))
					return false;
			}
			return true;
		}

		inline Path plan(World &root, Stats &st)
		{
			st = {};
			Shaft s;
			if(!tee(root, 0) || !tee(root, 1) || !root.Collision() || !s.find(root))
				return {};
			st.stage = "entry";
			if(!eligible(root, s))
				return {};
			const int a = st.lead = pos(root, 0).x <= pos(root, 1).x ? 0 : 1;
			auto work = copy(root), shelf = copy(root);
			Path path;
			st.stage = "launch";
			if(!first(root, *shelf, s, a, path, st))
				return {};
			st.stage = "second approach";
			if(!pull(*shelf, *work, s, a, path, st))
				return {};
			st.stage = "rise";
			if(!rise(*work, *shelf, s, a, path, st))
				return {};
			st.stage = "replay";
			if(!replay(root, *shelf, path, s))
				return {};
			st.stage = "done";
			return path;
		}

		inline Path plan(World &root)
		{
			Stats st;
			return plan(root, st);
		}
	} // namespace Tall

	namespace Drops
	{
		using namespace Duo;
		using Rooms::Map;
		using Route::Field;
		using Route::Stat;

		struct Passage
		{
			int source = -1, ice = -1, target = -1;
			int entryMin = 0, entryMax = 0, top = 0, side = 0, high = 0, low = 0, dir = 0;
			int runway = -1;
			float approach() const { return (runway + 1) * 32.f - 15; }
			float shelf() const { return (low + 1) * 32.f - 15; }
			float span() const { return (entryMax - entryMin + 1) * 32.f; }
			float edge() const { return (dir < 0 ? entryMin : entryMax + 1) * 32.f; }
			float leave() const { return (side + (dir > 0)) * 32.f; }
			static Passage detect(const Map &g, int source)
			{
				const auto &f = g.f;
				Passage out;
				if(source < 0 || g.a[source].kind != 1)
					return out;
				float best = Route::INF;
				for(int ice : g.shortcuts(source))
				{
					const auto &a = g.a[ice];
					auto &doors = a.neighbors.at(source);
					for(auto &[target, exits] : a.neighbors)
					{
						if(target == source || g.a[target].kind != 1)
							continue;
						Passage d;
						d.source = source;
						d.ice = ice;
						d.target = target;
						d.entryMin = f.w;
						d.entryMax = -1;
						d.high = f.h;
						d.low = -1;
						float here = Route::INF, there = Route::INF;
						for(auto &link : doors)
							if(link.from - link.to == f.w)
							{
								if(d.entryMax >= 0 && d.top != link.from / f.w)
									continue;
								d.entryMin = std::min(d.entryMin, link.from % f.w);
								d.entryMax = std::max(d.entryMax, link.from % f.w);
								d.top = link.from / f.w;
								here = std::min(here, f.dist[link.to]);
							}
						if(d.entryMax < 0)
							continue;
						bool thaw = false;
						for(auto &link : exits)
						{
							int dx = link.to - link.from;
							if(std::abs(dx) != 1 || link.from / f.w < d.top)
								continue;
							if(d.dir && (dx != d.dir || d.side != link.from % f.w))
								continue;
							d.dir = dx;
							d.side = link.from % f.w;
							d.high = std::min(d.high, link.from / f.w);
							d.low = std::max(d.low, link.from / f.w);
							thaw |= f.thaw[link.to] != 0;
							there = std::min(there, f.dist[link.to]);
						}
						if(!d.dir || !thaw || d.low <= d.top || there >= here || there >= best)
							continue;
						int x = d.dir < 0 ? d.entryMin - 1 : d.entryMax + 1;
						for(int y = d.top - 1; y >= g.a[source].ty; --y)
						{
							int k = y * f.w + x;
							if(f.inside(x, y) && g.ids[k] == source && f.wall[k + f.w])
							{
								d.runway = y;
								break;
							}
						}
						if(d.runway < 0)
							continue;
						best = there;
						out = d;
					}
				}
				return out;
			}
		};

		// Brake before the target using the current native velocity.
		inline int steer(World &w, int i, float x, float tolerance = 2.5f)
		{
			const float v = vel(w, i).x;
			const float brake = tee(w, i)->IsGrounded() ? v : std::clamp(v * std::abs(v) / 3.f, -55.f, 55.f);
			return Team::sign(x - pos(w, i).x - brake, tolerance);
		}

		inline void grab(World &w, int i, Input &in)
		{
			auto &c = core(w, i);
			if(c.HookedPlayer() == w.cid(1 - i) || c.m_HookState == HOOK_FLYING)
				in.m_Hook = 1;
			else if(c.m_HookState == HOOK_IDLE)
			{
				vec2 ray;
				if(visibleHook(w, i, pos(w, 1 - i), ray, 24))
				{
					in.m_Hook = 1;
					aim(in, ray);
				}
			}
		}

		struct Run
		{
			Ptr world;
			Path path;
			explicit Run(World &w) : world(copy(w)) {}
			Run(const Run &r) : world(copy(*r.world)), path(r.path) {}
			Run(Run &&) = default;
			Run &operator=(Run &&) = default;
		};

		struct Planner
		{
			const Map &g;
			Stat &st;
			double until;
			bool verbose = false;
			bool time() const { return st.sec() < until; }
			bool advance(Run &r, const Pair &frame)
			{
				if(!time())
					return false;
				auto &w = *r.world;
				auto a = pos(w, 0), b = pos(w, 1);
				applyTick(w, frame);
				++st.sim;
				for(int i : {0, 1})
				{
					if(!tee(w, i) || !std::isfinite(pos(w, i).x) || !std::isfinite(pos(w, i).y) ||
						distance(pos(w, i), i ? b : a) > 80 || g.here(w, i) < 0 || g.f.tele[g.f.at(pos(w, i))])
						return false;
				}
				r.path.push_back(frame);
				return true;
			}
			bool at(World &w, int i, int room) const { return g.here(w, i) == room && Route::available(w, i); }
			bool pair(World &w, int room) const { return at(w, 0, room) && at(w, 1, room); }
			void report(const char *stage, Run &r)
			{
			}

			// Bring both tees to the lip's level, following the open room around
			// intervening shelves. On the far side leave the rear tee as the diver.
			bool level(Run &r, const Passage &d, int &holder)
			{
				auto &w = *r.world;
				float y = d.approach();
				auto ready = [&](int i) { return std::abs(pos(w, i).y - y) < 3.f && tee(w, i)->IsGrounded(); };
				if(!ready(0) || !ready(1))
				{
					int cell = g.f.at({d.edge() + d.dir * 128.f, y});
					auto local = g.retarget({cell}, d.source);
					for(int t = 0; t < 130 && !(ready(0) && ready(1)); ++t)
					{
						auto p = neutral(w);
						for(int i : {0, 1})
						{
							int k = local.at(pos(w, i));
							for(int n = 0; n < 5 && local.step[k] >= 0; ++n)
							{
								int j = local.step[k];
								if(j / local.w > k / local.w)
									break;
								k = j;
							}
							float target = local.center(k).x;
							if(ready(i) && (pos(w, i).x - d.edge()) * d.dir < 0)
								target = d.edge() - d.dir * (d.span() + 96.f);
							// Both bottom corners must clear the ledge. At 2px off
							// center the 28px body still rests on the adjacent tile.
							const bool overDrop = local.step[k] >= k + local.w - 1 && local.at(pos(w, i)) == k && tee(w, i)->IsGrounded();
							constexpr float clearance = 16.f - CCharacterCore::PhysicalSize() * .5f - 1.f;
							p[i].m_Direction = steer(w, i, target, overDrop ? clearance : 2.5f);
						}
						if(!advance(r, p) || !pair(w, d.source))
							return false;
					}
				}
				if(!ready(0) || !ready(1))
					return false;
				holder = d.dir * (pos(w, 1).x - pos(w, 0).x) > 0;
				if((pos(w, holder).x - d.edge()) * d.dir < -d.span() / 2)
				{
					bool jumped = false;
					for(int t = 0; t < 85; ++t)
					{
						float dx = d.dir * (pos(w, holder).x - d.edge());
						if(dx > 42 && ready(holder))
							break;
						auto p = neutral(w);
						auto &in = p[holder];
						in.m_Direction = steer(w, holder, d.edge() + d.dir * 86.f);
						if(!jumped && dx >= -d.span() - 64 && ready(holder) && !(core(w, holder).m_Jumped & 1))
						{
							in.m_Jump = 1;
							jumped = true;
						}
						if(!advance(r, p) || !pair(w, d.source))
							return false;
					}
				}
				return ready(holder) && (pos(w, holder).x - d.edge()) * d.dir >= -14.f;
			}

			// Recover from below. The free tee runs away from the entrance, maintaining
			// the grab around a corner, and can reattach through a permeable shelf.
			bool recover(Run &r, const Passage &d, int diver, float depth, int style)
			{
				auto &w = *r.world;
				int h = 1 - diver;
				bool hauling = false;
				for(int t = 0; t < 205; ++t)
				{
					if(pair(w, d.target))
						return true;
					if(!at(w, diver, d.target) || pos(w, h).y > d.shelf() + 34)
						return false;
					auto p = neutral(w);
					if(Route::available(w, h))
						p[h].m_Direction = steer(w, h, d.edge() - d.dir * depth);
					if(pos(w, h).y > d.high * 32.f - 16)
					{
						grab(w, diver, p[diver]);
						hauling |= p[diver].m_Hook != 0;
					}
					if(hauling)
						p[diver].m_Direction = d.dir;
					else if(style)
						p[diver].m_Direction = steer(w, diver, d.leave() + d.dir * (style == 1 ? 56.f : 104.f));
					if(!advance(r, p))
						return false;
				}
				return false;
			}

			bool coast(Run &r, const Passage &d, int diver)
			{
				auto &w = *r.world;
				for(int t = 0; t < 48; ++t)
				{
					if(at(w, diver, d.target) && tee(w, diver)->IsGrounded())
						return true;
					if(!at(w, 1 - diver, d.source) || pos(w, diver).y > d.shelf() + 6.f ||
						(tee(w, diver)->IsGrounded() && std::abs(vel(w, diver).x) < .5f && g.here(w, diver) == d.ice))
						return false;
					auto p = neutral(w);
					p[1 - diver].m_Direction = steer(w, 1 - diver, d.edge() - d.dir * 24.f);
					if(!advance(r, p))
						return false;
				}
				return false;
			}

			bool descent(Run &r, const Passage &d)
			{
				if(d.target < 0 || !pair(*r.world, d.source) || !time())
					return false;
				int h = -1;
				Run staging(r);
				if(!level(staging, d, h))
				{
					report("failed level", staging);
					return false;
				}
				report("level", staging);
				int i = 1 - h;
				const bool tunnel = std::abs(d.leave() - d.edge()) > 32.f;
				int attempts = 0, grabs = 0, landed = 0;
				for(float stand : {10.f, 3.f, 17.f, -5.f, 24.f})
					for(float depth : {32.f, 19.f, 45.f, 61.f, 76.f, 90.f})
					{
						if(!time())
							return false;
						if(depth > d.span() - 14.f)
							continue;
						Run approach(staging);
						auto &w = *approach.world;
						++st.exp;
						for(int t = 0; t < 125; ++t)
						{
							auto p = neutral(w);
							p[h].m_Direction = steer(w, h, d.edge() + d.dir * stand);
							p[i].m_Direction = steer(w, i, d.edge() - d.dir * depth);
							if(!advance(approach, p) || !at(w, h, d.source))
								break;
							float y = pos(w, i).y;
							if(y > d.shelf() + 8.f)
								break;
							if(y < (tunnel ? d.shelf() - 12.f : d.high * 32.f - 18.f))
								continue;
							++attempts;
							Run tug(approach);
							auto &v = *tug.world;
							bool attached = false;
							for(int hold = 1; hold <= 39; ++hold)
							{
								auto frame = neutral(v);
								grab(v, h, frame[h]);
								if(!frame[h].m_Hook)
									break;
								frame[h].m_Direction = d.dir;
								if(!advance(tug, frame) || !at(v, h, d.source))
									break;
								if(core(v, h).HookedPlayer() != v.cid(i))
								{
									if(core(v, h).m_HookState == HOOK_FLYING)
										continue;
									break;
								}
								if(!attached)
								{
									attached = true;
									++grabs;
								}
								if(pos(v, i).y > d.shelf() + 5 || pos(v, i).y < d.high * 32.f - 30)
									break;
								if(d.dir * (pos(v, i).x - d.leave()) < -std::max(0.f, d.dir * vel(v, i).x) * 12.f)
									continue;
								Run land(tug);
								if(!coast(land, d, i))
									continue;
								if(!landed)
									report("rescuer landing", land);
								++landed;
								for(int style : {0, 1, 2})
									for(float drop : {21.f, 38.f, 54.f})
									{
										if(!time())
											return false;
										Run attempt(land);
										if(recover(attempt, d, i, drop, style))
										{
											r = std::move(attempt);
											report("crossed", r);
											return true;
										}
										if(landed == 1 && style == 0 && drop == 21.f)
											report("rescue attempt", attempt);
									}
							}
							if(tunnel && tee(w, i)->IsGrounded() && (attached || (std::abs(vel(w, i).x) < .01f && std::abs(vel(w, h).x) < .01f && std::abs(pos(w, h).x - d.edge()) <= stand + 4.f)))
								break;
						}
					}

				return false;
			}
		};

		struct Well
		{
			int room = -1, tile = -1;
			float x = 0, y = 0;
			static Well detect(const Map &g, int room)
			{
				const auto &f = g.f;
				if(room < 0 || g.a[room].kind != 1)
					return {};
				for(auto &[id, doors] : g.a[room].neighbors)
				{
					if(g.a[id].kind != 2 || doors.size() != 1)
						continue;
					int k = doors.front().from;
					if(k - doors.front().to != f.w || f.step[k] != k - f.w || k % f.w == 0 || k % f.w + 1 == f.w || !f.wall[k - f.w - 1] || !f.wall[k - f.w + 1])
						continue;
					while(k + f.w < (int)g.ids.size() && g.ids[k + f.w] == room)
						k += f.w;
					if(k + f.w < (int)g.ids.size() && f.wall[k + f.w] && f.thaw[k])
						return {room, k, f.center(k).x, (k / f.w + 1) * 32.f - 15};
				}
				return {};
			}
			bool reached(const Map &g, World &w) const
			{
				bool center = false;
				for(int i : {0, 1})
				{
					if(g.here(w, i) != room || !Route::available(w, i) || !tee(w, i)->IsGrounded() ||
						std::abs(pos(w, i).x - x) > 48 || std::abs(pos(w, i).y - y) > 2 ||
						std::abs(vel(w, i).x) > .5f || core(w, i).m_HookState != HOOK_IDLE)
						return false;
					center |= g.f.at(pos(w, i)) == tile;
				}
				return center;
			}
		};

		// The next shaft is above an open hallway. Locate the last downward turn
		// of Field::step before the long approach to the shaft and the first floor
		// hazard on that approach. All steering decisions use the joint native world.
		struct Hall
		{
			int dir = 0;
			float edge = 0, turnY = 0, takeoff = 0;
			bool jump = false;
			bool find(const Map &g, const Well &goal, vec2 start)
			{
				const auto &f = g.f;
				dir = Team::sign(goal.x - start.x);
				if(!dir)
					return false;
				int k = f.at(start), turn = -1;
				while(k >= 0 && g.ids[k] == goal.room)
				{
					int j = f.step[k];
					if(j < 0 || j == k || g.ids[j] != goal.room || f.dist[j] >= f.dist[k])
						break;
					if(j / f.w > k / f.w)
						turn = j;
					k = j;
				}
				if(turn < 0)
					return false;
				edge = f.center(turn).x;
				turnY = turn / f.w * 32.f;
				int row = goal.tile / f.w;
				for(int col = turn % f.w; col != goal.tile % f.w; col += dir)
				{
					if(!f.inside(col, row))
						return false;
					if(f.ice[col + row * f.w])
					{
						takeoff = (col + (dir < 0)) * 32.f;
						jump = true;
						break;
					}
				}
				return true;
			}
			bool cross(Planner &proc, Run &r, const Well &goal) const
			{
				int lead = dir * (pos(*r.world, 1).x - pos(*r.world, 0).x) < 0;
				for(float spread : {42.f, 12.f, 76.f})
					for(float margin : {58.f, 30.f, 82.f})
					{
						if(!proc.time())
							return false;
						Run cur(r);
						auto &w = *cur.world;
						++proc.st.exp;
						bool turned[2]{}, launched[2]{};
						for(int t = 0; t < 280; ++t)
						{
							auto p = neutral(w);
							for(int i : {0, 1})
							{
								const auto here = pos(w, i);
								if(here.y >= turnY - 22.f)
									turned[i] = true;
								if(!turned[i])
								{
									p[i].m_Direction = steer(w, i, edge - dir * (i == lead ? spread : 0.f));
									continue;
								}
								float dx = dir * (takeoff - here.x);
								if(jump && !launched[i] && dx < margin && dx > 0 && tee(w, i)->IsGrounded() && !(core(w, i).m_Jumped & 1))
								{
									p[i].m_Jump = 1;
									launched[i] = true;
								}
								float target = goal.x;
								if(dir * (goal.x - here.x) < 100.f && dir * (pos(w, 1 - i).x - here.x) > 0)
									target -= dir * 38.f;
								p[i].m_Direction = steer(w, i, target);
							}
							if(!proc.advance(cur, p) || !proc.pair(w, goal.room))
								break;
							if(goal.reached(proc.g, w))
							{
								r = std::move(cur);
								proc.report("well", r);
								return true;
							}
						}
						proc.report("hall attempt", cur);
					}
				return false;
			}
		};

		struct Result
		{
			int passages = 0;
			int room = -1;
			bool well = false;
		};

		// Absolute deadline, measured with the caller's st.sec(). The source stays
		// unchanged. An empty return means that the requested descent was not reached.
		inline Path plan(World &source, const Map &g, Stat &st, double deadline, bool toWell = true, Result *result = nullptr, bool verbose = false)
		{
			if(result)
				*result = {};
			Planner proc{g, st, deadline, verbose};
			if(!proc.time() || !tee(source, 0) || !tee(source, 1))
				return {};
			int room = g.here(source, 0);
			if(room < 0 || g.a[room].kind != 1 || !proc.pair(source, room))
				return {};
			Run r(source);
			Result info;
			Well well = Well::detect(g, room);
			while(well.room < 0 && info.passages < 2)
			{
				auto d = Passage::detect(g, room);
				if(!proc.descent(r, d))
					return {};
				room = d.target;
				++info.passages;
				well = Well::detect(g, room);
			}
			if(well.room < 0)
				return {};
			info.room = room;
			if(toWell && proc.time())
			{
				Hall hall;
				if(hall.find(g, well, pos(*r.world, 0)))
					info.well = hall.cross(proc, r, well);
			}
			if(r.path.empty() || !proc.time())
				return {};
			Run replay(source);
			for(const auto &p : r.path)
				if(!proc.advance(replay, p))
					return {};
			if(!Route::same(*r.world, *replay.world) || !proc.pair(*replay.world, room) ||
				(info.well && !well.reached(g, *replay.world)) || !proc.time())
				return {};
			if(result)
				*result = info;
			return std::move(r.path);
		}
	}

	namespace Landing
	{
		using namespace Route;
		struct Gate
		{
			int from = -1, ice = -1, to = -1;
			std::vector<int> inlet, land;
			float rank = INF;
		};
		inline std::vector<Gate> detect(const Rooms::Map &g, int from)
		{
			std::vector<Gate> out;
			if(from < 0 || g.a[from].kind != 1)
				return out;
			auto &f = g.f;
			for(auto &[ice, links] : g.a[from].neighbors)
			{
				if(g.a[ice].kind != 2)
					continue;
				std::vector<int> above;
				int top = f.h;
				for(auto l : links)
					if(l.to == l.from + f.w)
					{
						above.push_back(l.from);
						top = std::min(top, l.from / f.w);
					}
				if(above.empty())
					continue;
				for(auto &[to, edges] : g.a[ice].neighbors)
				{
					if(g.a[to].kind != 1 || to == from)
						continue;
					Gate c{from, ice, to, above};
					for(auto l : edges)
						if(l.from + f.w == l.to && l.to / f.w > top)
						{
							c.land.push_back(l.to);
							c.rank = std::min(c.rank, f.dist[l.to]);
						}
					if(!c.land.empty())
						out.push_back(std::move(c));
				}
			}
			std::stable_sort(out.begin(), out.end(), [](auto &x, auto &y) { return x.rank < y.rank; });
			return out;
		}
		inline Field local(const Rooms::Map &g, const Gate &c)
		{
			auto field = g.retarget(c.land, c.from, false, c.ice);
			// The first player can already run on after landing while the second falls.
			auto dry = g.retarget(c.land, c.to);
			for(auto k : g.a[c.to].cells)
			{
				field.dist[k] = std::min(56.f, dry.dist[k]);
				field.step[k] = dry.step[k];
			}
			return field;
		}
		inline bool landed(World &w, int actor, const Rooms::Map &g, const Gate &c)
		{
			return g.here(w, actor) == c.to && free(w, actor, g.f);
		}
		struct Search
		{
			const Rooms::Map &g;
			Stat &st;
			double stop;
			bool verbose = false;
			Path plan(World &src, const Gate &c, int steps = 520)
			{
				auto guide = local(g, c);
				int lead = guide.metric(pos(src, 1)).d < guide.metric(pos(src, 0)).d;
				for(int detail : {0, 1})
					for(int i : {lead, 1 - lead})
					{
						if(st.sec() >= stop)
							return {};
						Route::Engine engine{guide, st, stop, detail, verbose};
						auto a = engine.plan(src, i, {}, 60, INF, steps);
						if(!a.success)
							continue;
						auto w = copy(src);
						play(*w, a.path);
						if(!landed(*w, i, g, c))
							continue;
						auto b = engine.plan(src, 1 - i, a.path, 60, 74, steps);
						if(!b.success)
							continue;
						reset(*w, src);
						play(*w, b.path);
						if(landed(*w, 0, g, c) && landed(*w, 1, g, c))
							return b.path;
					}
				return {};
			}
		};
	}

	namespace Arc
	{
		using namespace Landing;
		struct Box
		{
			int top = 0, roof = 0, x = 0, side = 1, width = 0, lane = 0, back = 0;
			int along(float at) const { return round_to_int((at - x) * side); }
			float world(int d) const { return (float)x + d * side; }
			bool detect(const Rooms::Map &g, const Gate &c)
			{
				if(c.inlet.size() < 2 || c.land.size() < 2)
					return false;
				auto &f = g.f;
				auto [a, b] = std::minmax_element(c.inlet.begin(), c.inlet.end());
				width = 32 * int(c.inlet.size());
				x = (*a % f.w + *b % f.w + 1) * 16;
				top = (*a / f.w + 1) * 32;
				if(*b - *a + 1 != (int)c.inlet.size() || top < 128 || c.land.front() / f.w < top / 32 + 9)
					return false;
				int target = f.center(c.land.front()).x;
				side = target > x ? 1 : -1;
				if(std::abs(target - x) < 100)
					return false;
				int row = *a / f.w, first = side == 1 ? *a % f.w : *b % f.w;
				int col = first;
				while(f.inside(col, row - 4) && g.ids[(row - 4) * f.w + col] == c.from)
					col -= side;
				back = std::abs(x - (col + (side == 1)) * 32);
				int j = first - side;
				while(f.inside(j, row + 1) && f.wall[(row + 1) * f.w + j])
					j -= side;
				if(!f.inside(j, row + 1))
					return false;
				lane = j * 32 + 16 - side * 64;
				if(!f.inside(lane / 32, row))
					return false;
				int r = row;
				while(r > 0 && g.ids[(r - 1) * f.w + (lane / 32)] == c.from)
					--r;
				roof = r * 32;
				return top - roof >= 200 && back > 420;
			}
		};
		struct Stats
		{
			int climbs = 0, ceiling = 0, runs = 0, mouth = 0, ice = 0, completed = 0, bad = 0;
			float maxX = -10000, mvx = 0;
			vec2 best{}, velocity{};
			void print() {}
		};
		struct Search
		{
			const Rooms::Map &g;
			const Gate &c;
			Stat &st;
			double deadline;
			bool verbose = false;
			Box b;
			Stats s;
			Path one(World &src, int i, const Path &schedule = {})
			{
				if(!b.detect(g, c))
					return {};
				int other = 1 - i;
				auto w = copy(src), v = copy(src);
				Path prep, leg;

				auto tick = [&](World &w, Input u, int n) {
					Pair pair = neutral(w);
					pair[i] = u;
					if(n < (int)schedule.size())
						pair[other] = schedule[n][other];
					applyTick(w, pair);
					++st.sim;
					return pair;
				};
				auto trial = [&](int reach, int depth, int duration) {
					++s.runs;
					reset(*v, *w);
					leg.clear();
					bool crossed = false;
					vec2 enter{}, speed{};
					for(int k = 0; k < 115; ++k)
					{
						vec2 p = pos(*v, i);
						Input u = neutral(tee(*v, i)->GetLatestInput());
						u.m_Direction = b.side;
						if(k > 0 && k <= duration)
						{
							u.m_Hook = 1;
							aim(u, vec2((float)reach * b.side, (float)b.roof - p.y - depth));
						}
						auto command = tick(*v, u, (int)prep.size() + k);
						leg.push_back(command);
						p = pos(*v, i);
						float x = b.along(p.x);
						int area = g.here(*v, i);
						if(area == c.from)
						{
							if(x > 100 || p.y > b.top + 80 || k > 70)
								return false;
							if(x > -70)
								s.mvx = std::max(s.mvx, vel(*v, i).x * b.side);
						}
						else if(area == c.ice)
						{
							if(!crossed)
							{
								++s.mouth;
								enter = p;
								speed = vel(*v, i);
								crossed = true;
							}
							if(p.y > b.top + 124)
							{
								if(x > s.maxX)
								{
									s.maxX = x;
									s.best = enter;
									s.velocity = speed;
								}
								if(vel(*v, i).x * b.side < .2f)
									return false;
							}
							if(p.y > b.top + 70)
								++s.ice;
						}
						else if(area == c.to)
						{
							if(!landed(*v, i, g, c))
								continue;
							if(!schedule.empty() && !landed(*v, other, g, c))
								return false;

							++s.completed;
							return true;
						}
						else
						{
							++s.bad;
							return false;
						}
					}
					return false;
				};
				for(int pull : {260, 180, 320, 120})
					for(int start : {40, 6, 154, 96})
					{
						++s.climbs;
						reset(*w, src);
						prep.clear();
						int high = -1, first = -1;
						for(int t = 0; t < 130 && st.sec() < deadline; t++)
						{
							vec2 p = pos(*w, i), vel0 = vel(*w, i);
							int d = b.along(p.x);
							auto &a = core(*w, i);
							if(high < 0 && p.y < b.top - 14)
								high = t;
							if(p.y <= b.roof + 20 && first < 0)
							{
								first = t;
								++s.ceiling;
							}
							if(high >= 0 && p.y < b.roof + 110 && vel0.y >= -.5f && d >= -b.back + 14 && d < -260)
							{
								for(int reach : {180, 240, 300, 342, 115, 90, 64})
									for(int duration : {19, 17, 15, 13, 32, 11, 9, 7})
									{
										if(st.sec() >= deadline)
											return {};
										if(trial(reach, 1, duration))
										{
											prep.insert(prep.end(), leg.begin(), leg.end());
											return prep;
										}
									}
							}
							if(first >= 0 && t > first + 32)
								break;
							Input u = neutral(tee(*w, i)->GetLatestInput());
							u.m_Jump = !t && tee(*w, i)->IsGrounded();
							if(high < 0)
							{
								u.m_Direction = Team::sign(b.lane - p.x - vel0.x * 2, 5);
								if(a.m_HookState == HOOK_IDLE || a.m_HookState == HOOK_FLYING || (a.m_HookState == HOOK_GRABBED && a.m_HookPos.y < p.y - 46))
								{
									u.m_Hook = 1;
									aim(u, {-100.f * b.side, -float(pull)});
								}
							}
							else
							{
								u.m_Direction = -b.side;
								if(vel0.y >= -7 && p.y > b.roof + 105 && !(a.m_Jumped & 3))
									u.m_Jump = 1;
								if(t > high + 1 && d > -b.back + start)
								{
									u.m_Hook = 1;
									aim(u, {-230.f * b.side, b.roof - 4.f - p.y});
								}
							}

							prep.push_back(tick(*w, u, t));
							if(g.here(*w, i) != c.from)
								break;
						}
					}
				return {};
			}
			Path combine(World &src, const Path &a, const Path &d, int off)
			{
				auto w = copy(src);
				Path result;
				const int delay[] = {std::max(0, -off), std::max(0, off)};
				const Path *plans[] = {&a, &d};
				int n = std::max(delay[0] + int(a.size()), delay[1] + int(d.size()));
				for(int t = 0; t < n + 8; ++t)
				{
					Pair pair = neutral(*w);
					for(int i : {0, 1})
					{
						int j = t - delay[i];
						if(j >= 0 && j < (int)plans[i]->size())
							pair[i] = (*plans[i])[j][i];
						else if(j >= 0 && landed(*w, i, g, c))
							pair[i].m_Direction = b.side;
					}
					applyTick(*w, pair);
					++st.sim;
					result.push_back(pair);
					for(int i : {0, 1})
					{
						int area = g.here(*w, i);
						if(area != c.from && area != c.ice && area != c.to)
							return {};
					}
					if(landed(*w, 0, g, c) && landed(*w, 1, g, c))
						return result;
				}
				return {};
			}
			Path solve(World &src)
			{
				auto a = one(src, 0);
				if(a.empty())
					return {};
				auto d = one(src, 1);
				if(d.empty())
					return {};
				std::vector<int> offsets;
				for(int i = -40; i <= 40; ++i)
					offsets.push_back(i);
				auto cost = [&](int t) { return std::max(int(a.size()) + std::max(-t, 0), int(d.size()) + std::max(t, 0)); };
				std::stable_sort(offsets.begin(), offsets.end(), [&](int l, int r) { return std::pair(cost(l), std::abs(l)) < std::pair(cost(r), std::abs(r)); });
				for(int delta : offsets)
				{
					if(st.sec() >= deadline)
						return {};
					auto p = combine(src, a, d, delta);
					if(!p.empty())
					{
						return p;
					}
				}
				return {};
			}
		};
	}

	namespace Upwell
	{
		using namespace Route;

		// Depth is positive inside the well and negative on the exit ledge.
		struct Shaft
		{
			int from = -1, ice = -1, to = -1, axis = 0;
			float edge = 0, width = 0, bottom = 0, top = 0, floor = 0, shelf = 0;
			float depth(vec2 p) const { return axis * (p.x - edge); }
			float across(vec2 v) const { return axis * v.x; }

			static Shaft detect(const Rooms::Map &rooms, int from, int ice = -1)
			{
				auto &areas = rooms.a;
				auto &f = rooms.f;
				if(from < 0 || from >= int(areas.size()) || areas[from].kind != 1)
					return {};
				for(auto &pair : areas[from].neighbors)
				{
					int id = pair.first;
					if(ice >= 0 && id != ice)
						continue;
					auto &a = areas[id];
					int cols = a.rx - a.lx + 1, rows = a.by - a.ty + 1;
					if(a.kind != 2 || cols < 3 || rows <= cols || a.ty < 2 || a.by + 2 >= f.h || a.lx < 1 || a.rx + 1 >= f.w ||
						int(a.cells.size()) != cols * rows)
						continue;
					int up = rooms.ids[(a.ty - 1) * f.w + a.lx];
					if(up < 0 || up == from || areas[up].kind != 1)
						continue;
					int y = a.by + 1;
					while(y < f.h && rooms.ids[y * f.w + a.lx] == from)
						++y;
					if(y >= f.h || y - a.by < 3)
						continue;
					bool ok = true;
					for(int x = a.lx; x <= a.rx && ok; ++x)
					{
						ok = rooms.ids[(a.ty - 1) * f.w + x] == up && f.wall[y * f.w + x] && f.thaw[(y - 1) * f.w + x];
						for(int j = a.by + 1; j < y && ok; ++j)
							ok = rooms.ids[j * f.w + x] == from;
					}
					if(!ok)
						continue;
					for(int axis : {1, -1})
					{
						int x = axis > 0 ? a.lx : a.rx;
						int ledge = a.ty * f.w + x - axis;
						if(rooms.ids[ledge] != up || !f.thaw[ledge] || !f.thaw[ledge - f.w] || !f.wall[ledge + f.w])
							continue;
						bool walls = true;
						for(int j = a.ty + 1; j <= a.by && walls; ++j)
							walls = f.wall[j * f.w + a.lx - 1] && f.wall[j * f.w + a.rx + 1];
						if(!walls)
							continue;
						return {from, id, up, axis, f.center(ledge).x + 16.f * axis, 32.f * cols,
							(a.by + 1) * 32.f, a.ty * 32.f, y * 32.f - 15.f, (a.ty + 1) * 32.f - 15.f};
					}
				}
				return {};
			}
		};

		namespace Detail
		{
			struct Search
			{
				const Rooms::Map &rooms;
				const Shaft &a;
				Stat &st;
				double stop;
				bool debug;
				int lead = 0;
				bool expired() const { return st.sec() >= stop; }
				float d(World &w, int i) const { return a.depth(pos(w, i)); }
				float v(World &w, int i) const { return a.across(vel(w, i)); }
				bool dry(World &w, int i, int room) const { return rooms.here(w, i) == room && free(w, i, rooms.f); }
				bool floor(World &w, int i) const
				{
					return dry(w, i, a.from) && std::abs(pos(w, i).y - a.floor) < 2.f && tee(w, i)->IsGrounded();
				}
				// The tile phase precedes deferred movement. A fast tee can land in air
				// during the same tick in which the ledge removed the freeze timer.
				bool onThaw(World &w, int i) const
				{
					return tee(w, i)->m_FreezeTime > 1 && rooms.here(w, i) == a.to && rooms.f.thaw[rooms.f.at(pos(w, i))];
				}
				void report(const char *phase, World &w, const Path &out) const
				{
				}
				bool step(World &w, const Pair &p)
				{
					applyTick(w, p);
					++st.sim;
					for(int i : {0, 1})
					{
						auto *ch = tee(w, i);
						if(!ch)
							return false;
						auto &c = *ch->Core();
						auto x = c.m_Pos;
						if(!std::isfinite(x.x) || !std::isfinite(x.y) || !std::isfinite(c.m_Vel.x) || !std::isfinite(c.m_Vel.y) ||
							c.m_DeepFrozen || ch->GameLayerClipped(x) || mask(w, i) != 3)
							return false;
						int k = rooms.here(x);
						if(k != a.from && k != a.ice && k != a.to)
							return false;
						if(ch->m_FreezeTime)
							++st.frozen;
						if(c.HookedPlayer() == w.cid(1 - i))
							++st.catchCount;
					}
					return true;
				}
				bool append(World &w, Path &out, Pair p)
				{
					if(!step(w, p))
						return false;
					out.push_back(p);
					return true;
				}

				// Approximate the stopping distance for one tick of ground friction. The
				// native step decides where the character actually comes to rest.
				int steer(World &w, int i, float target) const
				{
					float drag = core(w, i).m_Tuning.m_GroundFriction;
					float drift = drag < .99f ? v(w, i) * drag / (1.f - drag) : 0.f;
					return a.axis * Team::sign(target - d(w, i) - drift, 1.f);
				}
				bool approach(World &w, Path &out)
				{
					int budget = std::clamp(int((std::max(0.f, -std::min(d(w, 0), d(w, 1))) + a.width) / 4.f) + 70, 90, 280);
					for(int t = 0; t < budget && !expired(); ++t)
					{
						if(floor(w, 0) && floor(w, 1) && std::max(d(w, 0), d(w, 1)) > a.width * .4f)
						{
							lead = d(w, 0) <= d(w, 1) ? 0 : 1;
							return true;
						}
						auto p = neutral(w);
						for(int i : {0, 1})
						{
							if(d(w, i) < a.width - 16.f)
								p[i].m_Direction = a.axis;
							if(!switchTo(w, i, WEAPON_HAMMER, p[i]))
								return false;
						}
						if(!append(w, out, p))
							return false;
					}
					return false;
				}

				// Drive the partner against the far wall, then align the jumper so that
				// its lateral motion lasts until it clears the lip of the ice.
				bool position(World &w, Path &out, float target)
				{
					int lower = 1 - lead;
					for(int t = 0; t < 128 && !expired(); t++)
					{
						if(!floor(w, 0) || !floor(w, 1))
							return false;
						if(d(w, lower) >= a.width - 16.f && std::abs(d(w, lead) - target) <= 1.f &&
							std::abs(v(w, lead)) < .25f && std::abs(v(w, lower)) < .25f &&
							core(w, lower).m_ActiveWeapon == WEAPON_HAMMER && !tee(w, lower)->GetReloadTimer() &&
							!(core(w, lead).m_Jumped & 1))
							return true;
						auto p = neutral(w);
						p[lower].m_Direction = a.axis;
						p[lead].m_Direction = steer(w, lead, target);
						if(!switchTo(w, lower, WEAPON_HAMMER, p[lower]) || !append(w, out, p))
							return false;
					}
					report("alignment timeout", w, out);
					return false;
				}

				// A hammer impulse onto a jumping tee gives vertical speed. The last
				// controllable inputs before freezing determine lateral drift in the well.
				bool launch(World &w, Path &out)
				{
					int lower = 1 - lead;
					World work;
					Path leg;
					leg.reserve(90);
					float best = a.floor;
					for(int delay : {3, 2, 1, 4})
						for(int move : {0, -1, 1})
							for(int push : {-1, 0, 1})
								for(int after : {-1, 0, 1})
								{
									if(expired())
										return false;
									++st.exp;
									reset(work, w);
									leg.clear();
									bool frozen = false;
									for(int t = 0; t < 84; t++)
									{
										auto p = neutral(work);
										auto &u = p[lead];
										auto &b = p[lower];
										u.m_Jump = t == 0;
										u.m_Direction = a.axis * (t < delay ? move : after);
										if(t < delay)
											b.m_Direction = a.axis * push;
										if(t == delay)
										{
											vec2 delta = pos(work, lead) - pos(work, lower);
											if(length(delta) >= 2.25f * CCharacterCore::PhysicalSize())
												break;
											aim(b, delta);
											b.m_Fire = cycle(b.m_Fire, true);
										}
										bool ledge = onThaw(work, lead);
										if(!append(work, leg, p) || !floor(work, lower))
											break;
										if(t == delay && tee(work, lower)->GetAttackTick() != work.GameTick() - 1)
											break;
										auto x = pos(work, lead);
										best = std::min(best, x.y);
										if(rooms.here(work, lead) == a.ice && tee(work, lead)->m_FreezeTime)
											frozen = true;
										if(frozen && ledge && dry(work, lead, a.to) && d(work, lead) < 0)
										{
											out.insert(out.end(), leg.begin(), leg.end());
											reset(w, work);
											return true;
										}
										if((x.y > a.bottom && t > 12) || vel(work, lead).y > 3.f)
											break;
									}
								}

					return false;
				}

				bool stable(World &w, int ticks)
				{
					auto coast = copy(w);
					for(int t = 0; t < ticks; t++)
					{
						if(!step(*coast, neutral(*coast)) || !dry(*coast, 0, a.to) || !dry(*coast, 1, a.to))
							return false;
					}
					return true;
				}
				bool rescue(World &w, Path &out)
				{
					int lower = 1 - lead;
					World work;
					Path leg;
					leg.reserve(100);
					int grabs = 0;
					// Start the second jump during the first tee's descent. The wait and
					// re-aim alternatives also cover a stationary pull from the ledge.
					for(int wait : {0, 4, 8, 12, 16, 20, 24})
						for(int air : {6, 5, -1})
							for(int offset : {0, 4, 8})
							{
								if(expired())
									return false;
								++st.exp;
								reset(work, w);
								leg.clear();
								int grip = -1;
								bool frozen = false;
								for(int t = 0; t < 105; t++)
								{
									auto p = neutral(work);
									auto &u = p[lead];
									auto &b = p[lower];
									int flight = t - wait;
									b.m_Jump = flight == 0 || (air > 0 && flight == air);
									if(grip < 0)
									{
										if(tee(work, lead)->IsGrounded())
											u.m_Direction = steer(work, lead, -6.f);
										else if(d(work, lead) > -1.f)
											u.m_Direction = -a.axis;
										if(core(work, lead).m_HookState == HOOK_FLYING)
											u.m_Hook = 1;
										else if(flight >= 5 + offset && core(work, lead).m_HookState == HOOK_IDLE)
										{
											vec2 ray;
											if(visibleHook(work, lead, pos(work, lower), ray, 6))
											{
												aim(u, ray);
												u.m_Hook = 1;
											}
										}
									}
									else
									{
										u.m_Hook = 1;
										u.m_Direction = -a.axis;
										u.m_Jump = t == grip + 3;
									}
									bool ledge = onThaw(work, lower);
									if(!append(work, leg, p) || !dry(work, lead, a.to))
										break;
									if(rooms.here(work, lower) == a.ice && tee(work, lower)->m_FreezeTime)
										frozen = true;
									if(core(work, lead).HookedPlayer() == work.cid(lower))
									{
										if(grip < 0)
										{
											grip = t;
											++grabs;
										}
									}
									else if(grip >= 0)
										break;
									if(grip < 0 && flight > 25)
										break;
									if(frozen && grip >= 0 && ledge && dry(work, lower, a.to) && d(work, lower) < 0)
									{
										if(!append(work, leg, neutral(work)) || !dry(work, 0, a.to) || !dry(work, 1, a.to) || !stable(work, 32))
											break;

										reset(w, work);
										out.insert(out.end(), leg.begin(), leg.end());
										return true;
									}
								}
							}

					return false;
				}

				bool verify(World &w, const Path &out, World &end)
				{
					int ice = 0, thawed = 0;
					bool hit = false, pulled = false;
					for(auto &p : out)
					{
						bool ledge[2] = {onThaw(w, 0), onThaw(w, 1)};
						if(!step(w, p))
							return false;
						for(int i : {0, 1})
						{
							int k = rooms.here(w, i);
							if(k == a.ice && tee(w, i)->m_FreezeTime > 0)
								ice |= 1 << i;
							if((ice & (1 << i)) && ledge[i] && dry(w, i, a.to))
								thawed |= 1 << i;
							if((thawed & (1 << i)) && !dry(w, i, a.to))
								return false;
						}
						hit |= tee(w, 1 - lead)->GetAttackTick() == w.GameTick() - 1 && core(w, 1 - lead).m_ActiveWeapon == WEAPON_HAMMER;
						pulled |= core(w, lead).HookedPlayer() == w.cid(1 - lead) && rooms.here(w, 1 - lead) == a.ice;
					}
					return ice == 3 && thawed == 3 && hit && pulled && same(w, end) && stable(w, 32);
				}
				Path solve(World &src)
				{
					auto entry = copy(src);
					Path prefix;
					if(!approach(*entry, prefix))
						return {};
					report("approach", *entry, prefix);
					auto &tuning = core(*entry, lead).m_Tuning;
					float drag = tuning.m_AirFriction;
					float travel = drag > 0.f && drag < 1.f ? float(tuning.m_AirControlSpeed) * drag / (1.f - drag) : a.width * .6f;
					float nominal = std::clamp(std::round(travel), a.width * .45f, a.width * .68f);
					for(float delta : {0.f, -2.f, 2.f, -5.f, 5.f})
					{
						if(expired())
							return {};
						auto w = copy(*entry);
						Path out = prefix;
						if(!position(*w, out, nominal + delta))
							continue;
						report("staged", *w, out);
						if(!launch(*w, out))
							continue;
						report("first thaw", *w, out);
						if(!rescue(*w, out))
							continue;
						report("both up", *w, out);
						auto replay = copy(src);
						if(verify(*replay, out, *w))
							return out;
					}
					return {};
				}
			};
		}

		// stop is an absolute deadline relative to st.start. A successful path starts
		// at the next tick of src. The caller keeps ownership of the original world.
		inline Path plan(World &src, const Rooms::Map &rooms, Stat &st, double stop, int ice = -1, bool debug = false)
		{
			if(st.sec() >= stop || !tee(src, 0) || !tee(src, 1))
				return {};
			for(int i : {0, 1})
			{
				auto &c = core(src, i);
				if(!std::isfinite(c.m_Pos.x) || !std::isfinite(c.m_Pos.y) || !std::isfinite(c.m_Vel.x) || !std::isfinite(c.m_Vel.y) ||
					c.m_Solo || c.m_HookHitDisabled || c.m_DeepFrozen || mask(src, i) != 3)
					return {};
			}
			int from = rooms.here(src, 0);
			if(from < 0 || rooms.here(src, 1) != from || !src.Teams()->CanCollide(src.cid(0), src.cid(1)))
				return {};
			auto a = Shaft::detect(rooms, from, ice);
			if(a.ice < 0)
				return {};
			Detail::Search search{rooms, a, st, stop, debug};
			return search.solve(src);
		}
	}

	namespace Arch
	{
		using namespace Route;
		enum class Shape
		{
			None,
			Arch,
			Drop
		};
		struct Gate
		{
			Shape shape = Shape::None;
			int from = -1, ice = -1, to = -1, axis = 0;
			float left = 0, right = 0, enter = 0, roof = 0, far = 0, base = 0;
			float x(vec2 p) const { return p.x * axis; }
			bool done(World &w, const Rooms::Map &g) const
			{
				return shape != Shape::None && g.here(w, 0) == to && g.here(w, 1) == to && free(w, 0, g.f) && free(w, 1, g.f);
			}
		};

		inline Gate detect(World &w, const Rooms::Map &g)
		{
			if(!tee(w, 0) || !tee(w, 1))
				return {};
			auto &f = g.f;
			int id = g.here(w, 0);
			if(id < 0 || g.here(w, 1) != id || g.a[id].kind != 1)
				return {};
			auto route = g.along(f.at(pos(w, 0)), 3);
			if(route.size() != 3 || route[1] < 0 || route[2] < 0 || g.a[route[1]].kind != 2 || g.a[route[2]].kind != 1)
				return {};
			auto &r = g.a[route[1]];
			auto a = r.neighbors.find(id), b = r.neighbors.find(route[2]);
			if(a == r.neighbors.end() || b == r.neighbors.end())
				return {};
			for(auto ent : a->second)
				for(auto out : b->second)
				{
					int ds = ent.to - ent.from, dt = out.to - out.from;
					if(std::abs(ds) != f.w)
						continue;
					auto shape = ds == f.w && dt == f.w ? Shape::Arch : ds == -f.w && std::abs(dt) == 1 ? Shape::Drop :
															      Shape::None;
					if(shape == Shape::None)
						continue;
					int axis = Team::sign(float(out.from % f.w - ent.from % f.w));
					if(!axis || (shape == Shape::Drop && axis != dt))
						continue;
					Gate h{shape, id, route[1], route[2], axis};
					h.enter = f.center(ent.from).y + (ds > 0 ? 16.f : -16.f);
					h.left = INF;
					h.right = -INF;
					h.far = INF;
					for(auto edge : a->second)
						if(edge.to - edge.from == ds && edge.from / f.w == ent.from / f.w)
						{
							h.left = std::min(h.left, h.x(f.center(edge.from)) - 16.f);
							h.right = std::max(h.right, h.x(f.center(edge.from)) + 16.f);
						}
					if(shape == Shape::Arch)
					{
						for(auto edge : b->second)
							if(edge.to - edge.from == dt && edge.from / f.w == out.from / f.w)
								h.far = std::min(h.far, h.x(f.center(edge.from)) - 16.f);
						if(h.far < h.right + 32.f || h.right - h.left < 64.f)
							continue;
						int col = round_to_int(axis * (h.right + 16.f)) / 32;
						int y = ent.from / f.w;
						if(!f.inside(col, y) || !f.wall[y * f.w + col])
							continue;
						while(y >= r.ty && f.wall[y * f.w + col])
							--y;
						if(y <= r.ty || g.ids[y * f.w + col] != h.ice || g.ids[(y - 1) * f.w + col] != h.ice)
							continue;
						h.roof = (y + 1) * 32.f;
						if(h.enter - h.roof < 64)
							continue;
					}
					else
					{
						h.far = h.x(f.center(out.from)) + 16.f;
						if(h.far - h.right < 32.f)
							continue;
						h.roof = f.center(out.from).y - 16.f;
						h.base = 0;
						for(auto edge : b->second)
							if(edge.to - edge.from == dt && edge.from % f.w == out.from % f.w)
								h.base = std::max(h.base, f.center(edge.from).y + 16.f);
					}
					return h;
				}
			return {};
		}
	}

	namespace Arch
	{
		struct Plan
		{
			Path path;
			Gate gate;
			int launches = 0, rescues = 0;
			bool ok() const { return !path.empty(); }
		};

		namespace Detail
		{
			struct Search
			{
				World &root;
				const Rooms::Map &g;
				Stat &st;
				double end;
				Gate h;
				Plan out;
				Search(World &w, const Rooms::Map &map, Stat &s, double deadline) : root(w), g(map), st(s), end(deadline), h(detect(w, map)) { out.gate = h; }
				bool live() const { return st.sec() < end; }
				float x(World &w, int i) const { return h.x(pos(w, i)); }
				float vx(World &w, int i) const { return h.axis * vel(w, i).x; }
				bool step(World &w, const Pair &p, Path &path)
				{
					applyTick(w, p);
					++st.sim;
					path.push_back(p);
					for(int i : {0, 1})
					{
						if(!tee(w, i))
							return false;
						int id = g.here(w, i);
						if(id != h.from && id != h.ice && id != h.to)
							return false;
					}
					return true;
				}
				bool accept(World &w, const Path &path)
				{
					if(!h.done(w, g) || path.empty() || w.GameTick() - root.GameTick() != int(path.size()))
						return false;
					auto q = copy(root);
					int passed = 0;
					for(auto &p : path)
					{
						applyTick(*q, p);
						++st.sim;
						for(int i : {0, 1})
						{
							if(!tee(*q, i))
								return false;
							int id = g.here(*q, i);
							if(id == h.ice)
								passed |= 1 << i;
							else if(id != h.from && id != h.to)
								return false;
						}
					}
					if(passed != 3 || !h.done(*q, g))
						return false;
					for(int i : {0, 1})
					{
						auto &a = core(w, i);
						auto &b = core(*q, i);
						if(a.m_Pos != b.m_Pos || a.m_Vel != b.m_Vel || b.m_LiveFrozen || a.m_Jumped != b.m_Jumped ||
							a.m_JumpedTotal != b.m_JumpedTotal || a.m_HookState != b.m_HookState || a.HookedPlayer() != b.HookedPlayer() ||
							a.m_HookPos != b.m_HookPos || a.m_HookTick != b.m_HookTick || a.m_ActiveWeapon != b.m_ActiveWeapon ||
							mask(w, i) != mask(*q, i) || tee(w, i)->GetReloadTimer() != tee(*q, i)->GetReloadTimer() ||
							tee(w, i)->GetAttackTick() != tee(*q, i)->GetAttackTick() || tee(w, i)->m_PrevPos != tee(*q, i)->m_PrevPos)
							return false;
					}
					out.path = path;
					return true;
				}

				bool pull(World &w, int i, const Path &pre)
				{
					int j = 1 - i;
					if(g.here(w, i) != h.to || !free(w, i, g.f) || g.here(w, j) != h.ice)
						return false;
					if(x(w, j) < h.far - CCharacterCore::PhysicalSize() - 2.f || pos(w, j).y > h.roof)
						return false;
					World v;
					Path tmp;
					const float reach = core(w, i).m_Tuning.m_HookLength;
					// Sweep along the accessible side of the wall. Re-aim after every thaw.
					for(int phase = 0; phase < 2 && live(); ++phase)
						for(int air : {16, 20, 23, 13, 28, 9})
							for(int tip : {25, 18, 12, 28, 5, 0})
							{
								if(!live())
									return false;
								++st.exp;
								++out.rescues;
								reset(v, w);
								tmp = pre;
								bool hooked = false;
								int push = phase == 0 ? 0 : 8;
								for(int k = 0; k < 144; ++k)
								{
									auto z = neutral(v);
									auto &u = z[i];
									auto p = pos(v, i);
									auto q = pos(v, j);
									int turn = Team::sign(h.far + 42 - x(v, i) - 2 * vx(v, i), 3);
									u.m_Direction = h.axis * (k < push ? 1 : turn);
									u.m_Jump = k == 0 || k == air;
									if(length(p - q) < reach - 28.f || hooked)
									{
										u.m_Hook = 1;
										aim(u, q + vec2(h.axis * tip, -12.f) - p);
									}
									if(hooked)
									{
										u.m_Direction = h.axis * (x(v, i) < h.far + 140 ? 1 : -1);
										u.m_Hook = q.y + 27 < p.y;
									}
									if(!step(v, z, tmp))
										break;
									hooked |= core(v, i).HookedPlayer() == v.cid(j);
									if(!hooked && k > air + 25)
										break;
									if(h.done(v, g))
										return accept(v, tmp);
								}
							}
					return false;
				}
				bool flight(World &v, Path &path)
				{
					for(int k = 0; k < 120; ++k)
					{
						auto z = neutral(v);
						for(int i : {0, 1})
							if(g.here(v, i) != h.to || !available(v, i))
								z[i].m_Direction = h.axis;
						if(!step(v, z, path))
							return false;
						if(h.done(v, g))
							return accept(v, path);
						for(int i : {0, 1})
						{
							if(k > 11 && pos(v, i).y > h.roof && vel(v, i).y >= 0 && x(v, i) < h.right)
								return false;
							if(k > 30 && x(v, i) < h.far - 44.f && tee(v, i)->IsGrounded())
								return false;
							if(g.here(v, i) == h.to && free(v, i, g.f) && g.here(v, 1 - i) == h.ice)
								return pull(v, i, path);
						}
					}
					return false;
				}
				// Search around a vertically stacked contact, with the rear tee reaching the ice first.
				// Timing is relative to the predicted arrival at the entrance, never the map tick.
				bool lob(World &v, const Path &pre, int lower)
				{
					int upper = 1 - lower;
					if(distance(pos(v, lower), pos(v, upper)) >= 63.f || !available(v, lower))
						return false;
					if(pos(v, lower).y - pos(v, upper).y < 24.f)
						return false;
					Pair p = neutral(v);
					for(int i : {0, 1})
					{
						if(core(v, i).m_ActiveWeapon != WEAPON_HAMMER || tee(v, i)->GetReloadTimer() > 0)
							return false;
						p[i].m_Direction = h.axis;
						aim(p[i], pos(v, 1 - i) - pos(v, i));
						p[i].m_Fire = cycle(p[i].m_Fire, true);
					}
					++out.launches;
					Path path = pre;
					if(!step(v, p, path))
						return false;
					for(int i : {0, 1})
						if(tee(v, i)->GetReloadTimer() < 9)
							return false;
					return flight(v, path);
				}
				struct Profile
				{ int brake, side, nearAnchor, farAnchor, lift, second, hop, delay; };
				bool launch(World &origin, int lead, const Path &approach, int late, int scale)
				{
					int trail = 1 - lead;
					const float run = core(origin, trail).m_Tuning.m_GroundControlSpeed;
					if(run < 1.f || run > 24.f)
						return false;
					const float rise = pos(origin, trail).y - h.enter;
					int high = round_to_int(rise / 10.f);
					// Locate the upper tee's takeoff by distance to the divider. The other tee brakes
					// during the ascent, then obtains sideways speed from the divider, or stays off hook.
					int before = round_to_int((h.right - x(origin, trail) - run * (high + 11)) / run) + late;
					if(before < 0 || before > 64)
						return false;
					auto frame = copy(origin);
					Path pre = approach;
					for(int t = 0; t < before; ++t)
					{
						auto z = neutral(*frame);
						for(int i : {0, 1})
						{
							z[i].m_Direction = h.axis;
							switchTo(*frame, i, WEAPON_HAMMER, z[i]);
						}
						if(!step(*frame, z, pre))
							return false;
					}
					float gap = x(*frame, lead) - x(*frame, trail);
					int brake = std::clamp(round_to_int(gap / run) - 1, 0, 9);
					int near = round_to_int(rise) + 75;
					int far = round_to_int((h.enter - h.roof) / 2.f);
					int contact = high + 3;
					World v;
					Path path;
					for(int m = 0; m < scale && live(); ++m)
					{
						Profile params[] = {{brake, 1, near, far, 6, 14, 18, 0}, {4, 6, 0, 0, 5, 11, 7, 0},
							{brake, 1, near - 5, far + 16, 6, 13, 16, 0}, {brake, 2, near, far, 6, 14, 18, 0},
							{brake, 1, near, far, 6, 14, 18, 1}, {brake - 1, 2, near + 10, far, 5, 14, 16, 0},
							{brake, 0, near + 20, far + 40, 6, 13, 16, 0}, {brake, 0, near - 12, far + 16, 5, 12, 16, 0}};
						auto b = params[m % 8];
						if(m >= 8)
						{
							b.brake += (m / 8) % 3 - 1;
							b.nearAnchor += ((m / 24) % 5 - 2) * 8;
							b.farAnchor += ((m / 16) % 3 - 1) * 24;
						}
						++st.exp;
						reset(v, *frame);
						path = pre;
						for(int n = 0; n <= contact + 3; ++n)
						{
							if(n >= contact - 3 && std::abs(x(v, lead) - x(v, trail)) <= 16 && distance(pos(v, lead), pos(v, trail)) < 63 && available(v, lead))
							{
								auto snap = copy(v);
								if(lob(*snap, path, lead))
									return true;
							}
							if(!available(v, lead) || x(v, trail) > h.right - 36)
								break;
							auto z = neutral(v);
							for(int i : {0, 1})
							{
								bool lo = i == lead;
								auto &c = z[i];
								switchTo(v, i, WEAPON_HAMMER, c);
								c.m_Direction = h.axis;
								if(lo && n >= b.side && n < b.side + b.brake)
									c.m_Direction = -h.axis;
								c.m_Jump = lo ? (n == b.lift || n == b.hop) : (n == 0 || n == b.second);
								if((lo ? b.nearAnchor : b.farAnchor) > 0 && n >= (lo ? b.lift - 2 + b.delay : 7))
								{
									c.m_Hook = 1;
									aim(c, vec2(h.axis * h.right, h.roof + (lo ? b.nearAnchor : b.farAnchor)) - pos(v, i));
								}
							}
							if(!step(v, z, path))
								break;
						}
					}
					return false;
				}
				// Re-time each ground approach with short braking and coasting pulses. Even a tee
				// already above normal speed must arrive in sync. All probes use both native tees.
				bool form(World &w, int lead, const Path &path)
				{
					const int trail = 1 - lead;
					const float run = core(w, trail).m_Tuning.m_GroundControlSpeed;
					if(run < 1.f || run > 24.f)
						return false;
					const int high = round_to_int((pos(w, trail).y - h.enter) / 10.f);
					const float gap = 2.f * CCharacterCore::PhysicalSize() + 2.f;
					const float target = h.right - run * (high + 12) + 2.f;
					struct Pulse
					{ int back, coast; };
					struct End
					{
						float cost;
						int n;
						Pulse p;
					};
					std::vector<End> options[2];
					World v;
					auto move = [&](int k, Pulse p, int i, Pair &z) {
						auto &a = z[i];
						a.m_Direction = h.axis * (k < p.back ? -1 : k < p.back + p.coast ? 0 :
														   1);
						switchTo(v, i, WEAPON_HAMMER, a);
					};
					for(int i : {trail, lead})
					{
						float dest = target + (i == lead ? gap : 0.f);
						float retreat = std::max(0.f, (x(w, i) - dest) / run);
						for(int b = 0; b <= std::min(50, 13 + int(retreat)) && live(); ++b)
							for(int coast = 0; coast <= 5; ++coast)
							{
								Pulse p{b, coast};
								++st.exp;
								reset(v, w);
								for(int k = 0; k < 80; ++k)
								{
									auto z = neutral(v);
									move(k, p, i, z);
									// Probe one runner while keeping the other on the outside.
									move(k, i == lead ? Pulse{b + 1, coast + 2} : Pulse{}, 1 - i, z);
									applyTick(v, z);
									++st.sim;
									if(!tee(v, 0) || !tee(v, 1) || g.here(v, i) != h.from)
										break;
									float dx = x(v, i) - dest;
									if(std::abs(dx) <= run + 1.f && std::abs(vx(v, i) - run) < .1f && tee(v, i)->IsGrounded())
										options[i].push_back({std::abs(dx), k + 1, p});
									if(dx > run + 1.f && k >= b + coast && vx(v, i) > 0.f)
										break;
								}
							}
					}
					struct Attempt
					{
						float cost;
						End front, back;
					};
					std::vector<Attempt> pairs;
					for(auto &a : options[lead])
						for(auto &b : options[trail])
							if(a.n == b.n)
								pairs.push_back({a.cost + b.cost + a.n * .04f, a, b});
					std::stable_sort(pairs.begin(), pairs.end(), [](auto &a, auto &b) { return a.cost < b.cost; });
					std::set<std::array<int, 3>> tried;
					for(auto &test : pairs)
					{
						if(!live() || tried.size() > 24)
							break;
						reset(v, w);
						Path pre = path;
						bool valid = true;
						for(int k = 0; k < test.front.n; ++k)
						{
							Pair z = neutral(v);
							move(k, test.front.p, lead, z);
							move(k, test.back.p, trail, z);
							if(!step(v, z, pre))
							{
								valid = false;
								break;
							}
						}
						if(!valid || std::abs(vx(v, lead) - run) > .1f || std::abs(vx(v, trail) - run) > .1f)
							continue;
						if(!tried.insert({round_to_int(x(v, lead)), round_to_int(x(v, trail)), int(vel(v, trail).y > 0)}).second)
							continue;
						if(launch(v, lead, pre, -1, 8))
							return true;
					}
					return false;
				}
				bool shoot()
				{
					for(int i : {0, 1})
						if(!tee(root, i)->GetWeaponGot(WEAPON_HAMMER))
							return false;
					int lead = x(root, 0) > x(root, 1) ? 0 : 1;
					Path path;
					World v;
					reset(v, root);
					for(int n = 0; n < 65; ++n)
					{
						if(free(v, 0, g.f) && free(v, 1, g.f) && tee(v, 0)->IsGrounded() && tee(v, 1)->IsGrounded() && vx(v, 0) >= 9.98f && vx(v, 1) >= 9.98f)
							break;
						auto z = neutral(v);
						for(int i : {0, 1})
						{
							z[i].m_Direction = h.axis;
							switchTo(v, i, WEAPON_HAMMER, z[i]);
						}
						if(!step(v, z, path))
							return false;
						if(x(v, lead) >= h.right - 130)
							break;
					}
					for(int late : {0, -1, 1, -2, 2, 3, -3})
						if(launch(v, lead, path, late, 8))
							return true;
					return form(v, lead, path);
				}

				// The first runner cleared the horizontal freeze. Move away from the lip while
				// lifting the second runner, then unfreeze only after they have cleared the lip.
				bool tow(World &start, int i, const Path &pre)
				{
					int j = 1 - i;
					if(g.here(start, i) != h.to || !free(start, i, g.f))
						return false;
					if(h.done(start, g))
						return accept(start, pre);
					World v;
					Path path;
					float height = h.base - h.roof;
					for(int delay : {0, 3, 6})
						for(float offset : {.79f, .65f, .98f, 1.24f})
							for(int second : {14, 10, 18, 22, 0})
							{
								if(!live())
									return false;
								++st.exp;
								++out.rescues;
								reset(v, start);
								path = pre;
								bool attached = false;
								for(int t = 0; t < 86; ++t)
								{
									auto z = neutral(v);
									auto &u = z[i];
									auto delta = pos(v, j) - pos(v, i);
									u.m_Direction = h.axis * Team::sign(h.far + offset * height - x(v, i) - 3.f * vx(v, i), 4);
									u.m_Jump = t == delay || (second && t == delay + second);
									if(g.here(v, j) == h.ice)
									{
										u.m_Hook = 1;
										aim(u, delta);
									}
									else if(x(v, j) >= h.far + 3 && length(delta) < 62 && tee(v, i)->GetReloadTimer() == 0)
									{
										aim(u, delta);
										u.m_Fire = cycle(u.m_Fire, true);
										z[j].m_Direction = h.axis;
									}
									if(!step(v, z, path) || g.here(v, i) != h.to)
										break;
									attached |= core(v, i).HookedPlayer() == v.cid(j);
									if(h.done(v, g))
										return accept(v, path);
									if(t > 5 && !attached)
										break;
								}
							}
					return false;
				}

				// A high jumper reaches the shaft after the lower runner. At contact the lower
				// runner has one input tick to redirect the impulse with their air jump.
				bool redirect(World &v, int lead, Path &path)
				{
					int high = 1 - lead;
					auto delta = pos(v, lead) - pos(v, high);
					if(!available(v, high) || length(delta) >= 63 || h.x(delta) <= 0 || tee(v, high)->GetReloadTimer() > 0 ||
						core(v, high).m_ActiveWeapon != WEAPON_HAMMER || g.here(v, lead) != h.ice)
						return false;
					++out.launches;
					auto z = neutral(v);
					auto &u = z[high];
					aim(u, delta);
					u.m_Fire = cycle(u.m_Fire, true);
					u.m_Direction = z[lead].m_Direction = h.axis;
					z[lead].m_Jump = 1;
					if(!step(v, z, path) || tee(v, high)->GetReloadTimer() < 9)
						return false;
					int wait = std::clamp(tee(v, lead)->m_FreezeTime + 12, 32, 512);
					for(int k = 0; k < wait; ++k)
					{
						if((k & 31) == 0 && !live())
							return false;
						if(g.here(v, lead) == h.to && free(v, lead, g.f))
							return tow(v, lead, path);
						if(g.here(v, lead) == h.ice && tee(v, lead)->IsGrounded() && vx(v, lead) < .25f)
							return false;
						z = neutral(v);
						if(k < 2)
							z[high].m_Direction = h.axis;
						if(!step(v, z, path))
							return false;
					}
					return false;
				}
				struct Dive
				{
					int run, brake, coast, jump;
					void move(Input &u, int t, int axis) const
					{
						if(t < 0)
							return;
						u.m_Direction = axis * (t < run ? 1 : t < run + brake  ? -1 :
									       t < run + brake + coast ? 0 :
													 1);
						u.m_Jump = t == jump;
					}
				};
				struct Entry
				{
					Dive control;
					int tick, phase;
					float x, y, speed;
				};
				bool intercept(World &start, int lead, const Path &pre, int scale)
				{
					int high = 1 - lead;
					World v;
					Path path;
					std::vector<Entry> lower, upper;
					float height = h.base - h.roof, run = core(start, lead).m_Tuning.m_GroundControlSpeed;
					auto sample = [&](int actor, Dive d, int phase) {
						++st.exp;
						reset(v, start);
						path.clear();
						bool jumper = actor == high;
						for(int t = -phase; t < (jumper ? 75 : 43); ++t)
						{
							auto z = neutral(v);
							d.move(z[actor], t, h.axis);
							if(!step(v, z, path))
								return;
							float y = pos(v, actor).y - h.enter, a = x(v, actor);
							if(jumper)
							{
								if(!available(v, actor) || y > 20)
									return;
								if(y < -20 || a < h.left + 13 || vel(v, actor).y < 8)
									continue;
							}
							else
							{
								if(y > height - 18)
									return;
								if(y < height * .30f || vx(v, actor) < 3.f || a < h.right - 14.f)
									continue;
							}
							(jumper ? upper : lower).push_back({d, t + 1, phase, a, y, vx(v, actor)});
						}
					};
					const int approach = round_to_int((h.left - x(start, lead)) / run) + 2;
					for(int a : {0, 1, 2, 3, -1, -2, 4})
						for(int b : {0, -1, 1, 2, -2})
							for(int c : {0, 1, -1, 2, -2, 3, -3, 4, -4, -5, -6})
							{
								if(!live())
									return false;
								if(std::abs(a) + std::abs(b) + std::abs(c) > scale)
									continue;
								for(int phase : {0, 1})
									sample(lead, {approach + a, 5 + b, 6 + c, -1}, phase);
							}
					if(lower.empty())
						return false;
					int jumpRun = round_to_int((h.left - x(start, high)) / run) - 5;
					for(int j : {1, 0, 2, 3})
						for(int b : {0, 1, -1, 2, -2})
							for(int c : {0, 1, -1, 2, -2, 3, -3, 4, -4})
							{
								if(!live())
									return false;
								if(std::abs(j - 1) + std::abs(b) + std::abs(c) > scale)
									continue;
								sample(high, {jumpRun, 6 + b, 9 + c, j}, 0);
							}
					struct Candidate
					{
						float cost;
						Entry a, b;
					};
					std::vector<Candidate> pairs;
					std::set<std::array<int, 6>> seen;
					for(auto &a : lower)
						for(auto &b : upper)
						{
							float dx = a.x - b.x, dy = a.y - b.y;
							if(dx < 5 || dy < 34 || dx * dx + dy * dy >= 63 * 63 || b.tick < a.tick || (b.tick - a.tick) % 2 != a.phase)
								continue;
							if(!seen.insert({int(a.x), int(a.y), int(a.speed * 100), int(b.x), int(b.y), int(b.speed * 10)}).second)
								continue;
							float cost = std::abs(a.y - height * .56f) * .4f + std::abs(a.x - h.right - 1) + std::abs(a.speed - 4.15f) * 20 +
								     std::abs(dx - 24) * .8f + std::abs(dy - 53) * .2f;
							pairs.push_back({cost, a, b});
						}
					std::stable_sort(pairs.begin(), pairs.end(), [](auto &a, auto &b) { return a.cost < b.cost; });
					int attempts = 0;
					for(auto &m : pairs)
					{
						if(!live() || ++attempts > 64)
							break;
						++st.exp;
						reset(v, start);
						path = pre;
						bool valid = true;
						for(int t = 0; t < m.b.tick; ++t)
						{
							auto z = neutral(v);
							m.a.control.move(z[lead], t - m.b.tick + m.a.tick, h.axis);
							m.b.control.move(z[high], t, h.axis);
							if(!step(v, z, path))
							{
								valid = false;
								break;
							}
						}
						if(valid && redirect(v, lead, path))
							return true;
					}
					return false;
				}

				// Bring both runners to the takeoff platform. The one closer to the floor leaves
				// first. On the upper shelf both must go around its open side before lining up.
				bool drop()
				{
					if(h.right - h.left < 56 || h.base - h.roof < 64 || h.base - h.roof > 160)
						return false;
					for(int i : {0, 1})
						if(!tee(root, i)->GetWeaponGot(WEAPON_HAMMER))
							return false;
					float run = core(root, 0).m_Tuning.m_GroundControlSpeed;
					if(run < 1.f || run > 24.f)
						return false;
					auto height = [&](World &w, int i) { return h.enter - pos(w, i).y; };
					int lead = height(root, 0) < height(root, 1) ? 0 : 1;
					if(std::abs(height(root, 0) - height(root, 1)) < 24)
						lead = (x(root, 0) > x(root, 1)) == (height(root, 0) < 70) ? 0 : 1;
					World v;
					Path path;
					for(int pass = 0; pass < 4 && live(); ++pass)
					{
						++st.exp;
						reset(v, root);
						path.clear();
						int first = lead ^ (pass & 1);
						bool ready = false;
						for(int t = 0; t < 100; ++t)
						{
							Pair z = neutral(v);
							ready = true;
							for(int i : {first, 1 - first})
							{
								auto &u = z[i];
								switchTo(v, i, WEAPON_HAMMER, u);
								bool lower = i == first;
								float y = height(v, i);
								float target = h.left - (lower ? 5.f : 12.f) * run - (lower ? 1.f : 3.f);
								if(lower && y > 218.f)
									target = std::min(target, h.left - 8.f * run);
								if(!lower && pass >= 2)
									target -= run;
								if(y < 65 && tee(v, i)->IsGrounded() && std::abs(target - x(v, i)) < 4)
									u.m_Direction = 0;
								else
									u.m_Direction = h.axis * Team::sign(target - x(v, i) - 3.f * vx(v, i), 3.5f);
								if(y > 65 || !tee(v, i)->IsGrounded() || std::abs(target - x(v, i)) > 5 || std::abs(vx(v, i)) > .2f ||
									core(v, i).m_ActiveWeapon != WEAPON_HAMMER || !free(v, i, g.f))
									ready = false;
							}
							if(ready || !step(v, z, path))
								break;
						}
						if(!ready)
							continue;
						for(int scale : {1, 3, 6})
							if(intercept(v, first, path, scale))
								return true;
					}
					return false;
				}
			};
		}
		inline Plan solve(World &w, const Rooms::Map &g, Stat &st, double deadline)
		{
			Detail::Search s(w, g, st, deadline);
			if(s.live() && s.h.shape == Shape::Arch)
				s.shoot();
			else if(s.live() && s.h.shape == Shape::Drop)
				s.drop();
			return std::move(s.out);
		}
	}

	namespace Undercut
	{
		using namespace Route;
		struct Gate
		{
			int from = -1, ice = -1, to = -1, side = 0;
			float edge = 0, back = 0, run = 0, ceiling = 0, shelf = 0, landing = 0, bottom = 0, far = 0, opening = 0;
			float x(World &w, int i) const { return side * pos(w, i).x; }
			static Gate detect(const Rooms::Map &g, int id)
			{
				auto &f = g.f;
				if(id < 0 || g.a[id].kind != 1)
					return {};
				for(int ice : g.shortcuts(id))
				{
					auto &region = g.a[ice];
					auto &links = region.neighbors.at(id);
					if(links.size() < 2 || links.size() > 5)
						continue;
					for(auto &[next, exits] : region.neighbors)
					{
						if(next == id || g.a[next].kind != 1)
							continue;
						for(auto lower : exits)
						{
							if(lower.to - lower.from != f.w)
								continue;
							int floor = lower.to;
							while(floor + f.w < int(g.ids.size()) && g.ids[floor + f.w] == next)
								floor += f.w;
							if(!f.thaw[floor])
								continue;
							int d = Team::sign(float(lower.from % f.w - links[0].from % f.w));
							if(!d)
								continue;
							Gate r{id, ice, next, d};
							r.edge = -INF;
							r.back = INF;
							int lip = -1;
							for(auto link : links)
								if(link.from - link.to == f.w)
								{
									float x = d * f.center(link.from).x;
									if(x + 16 > r.edge)
									{
										r.edge = x + 16;
										lip = link.from;
									}
									r.back = std::min(r.back, x - 16);
								}
							if(lip < 0 || lip < 2 * f.w || !f.wall[lip - f.w + d] || g.ids[lip - 2 * f.w + d] != id)
								continue;
							r.ceiling = f.center(lip).y - 16;
							r.run = r.ceiling - 47;
							r.bottom = f.center(floor).y + 1;
							r.landing = d * f.center(floor).x;
							r.shelf = f.center(lower.from).y - 31;
							if(r.landing - r.edge < 100 || r.shelf - r.ceiling < 45 || r.shelf - r.ceiling > 130)
								continue;
							for(auto right : exits)
								if(right.to - right.from == -d)
									r.far = d * f.center(right.to).x + 16;
							if(!r.far || r.back - r.far < 60)
								continue;
							int j = f.at({d * (r.far - 16.f), r.shelf + 30.f});
							while(f.inside(j % f.w - d, j / f.w) && f.wall[j])
								j -= d;
							if(g.ids[j] != next)
								continue;
							r.opening = d * f.center(j).x + 16;
							return r;
						}
					}
				}
				return {};
			}
		};
		struct Planner
		{
			const Rooms::Map &g;
			Gate h;
			Stat &st;
			double stop;
			bool debug = false;
			int formations = 0, tugs = 0, thaws = 0, lifts = 0, hauls = 0;
			float best = -INF;
			using Run = Drops::Run;
			bool tick(Run &r, const Pair &p)
			{
				auto &w = *r.world;
				applyTick(w, p);
				++st.sim;
				for(int i : {0, 1})
				{
					if(!tee(w, i))
						return false;
					int id = g.here(w, i);
					if(id != h.from && id != h.ice && id != h.to)
						return false;
				}
				r.path.push_back(p);
				return true;
			}
			int steer(World &w, int i, float x) const { return Drops::steer(w, i, x * h.side); }
			bool level(Run &r)
			{
				auto &w = *r.world;
				int near = h.x(w, 0) < h.x(w, 1) ? 0 : 1;
				for(int t = 0; t < 96; ++t)
				{
					bool ready = true;
					auto z = neutral(w);
					for(int i : {0, 1})
					{
						auto pt = pos(w, i);
						bool landed = pt.y >= h.run - 2 && tee(w, i)->IsGrounded();
						ready &= landed;
						if(!landed || h.x(w, i) < h.edge + 20.f)
							z[i].m_Direction = steer(w, i, h.edge + (i == near ? 94.f : 179.f));
						switchTo(w, i, WEAPON_HAMMER, z[i]);
					}
					if(ready)
						return true;
					if(!tick(r, z))
						break;
				}
				return false;
			}
			bool second(Run &r, int i);
			bool dive(Run &r, int i)
			{
				const int j = 1 - i;
				for(int offset : {104, 72, 139, 48, 174})
					for(int start : {9, 5, 13, 1, 17})
						for(int turn : {-2, 7, 15, 20, 25})
						{
							if(st.sec() >= stop)
								return false;
							Run approach(r);
							auto &w = *approach.world;
							int enter = -1;
							++st.exp;
							for(int t = 0; t < 88; ++t)
							{
								auto z = neutral(w);
								float dx = h.edge - h.x(w, i);
								if(enter < 0 && pos(w, i).y > h.run + start)
									enter = t;
								z[i].m_Direction = dx > turn ? h.side : -h.side;
								if(enter < 0)
								{
									z[j].m_Direction = steer(w, j, h.edge + offset);
								}
								else
								{
									z[j].m_Direction = h.side;
									if(core(w, j).HookedPlayer() == w.cid(i) || core(w, j).m_HookState == HOOK_FLYING)
										z[j].m_Hook = 1;
									else if(t - enter < 5)
									{
										aim(z[j], pos(w, i) - pos(w, j));
										z[j].m_Hook = 1;
									}
								}
								if(!tick(approach, z) || !free(w, j, g.f))
									break;
								if(enter < 0)
									continue;
								if(t - enter > 4 && core(w, j).HookedPlayer() != w.cid(i))
									break;
								if(pos(w, i).y > h.shelf + 3 || t - enter > 35)
									break;
								if(vel(w, i).x * h.side < 8 || h.x(w, i) < h.edge + 27)
									continue;
								++tugs;
								Run landing(approach);
								auto &v = *landing.world;
								for(int k = 0; k < 55; ++k)
								{
									auto p = neutral(v);
									p[j].m_Direction = steer(v, j, h.back + 22);
									if(!tick(landing, p))
										break;
									best = std::max(best, h.x(v, i) - h.landing);
									if(g.here(v, i) == h.to && free(v, i, g.f))
									{
										++thaws;

										if(second(landing, i))
										{
											r = std::move(landing);
											return true;
										}
										break;
									}
									if(h.x(v, i) < h.landing - 52 && std::abs(vel(v, i).x) < .1f)
										break;
								}
							}
						}
				return false;
			}
			Path solve(World &src)
			{
				if(h.from < 0 || st.sec() >= stop)
					return {};
				Run r(src);
				if(!level(r))
				{
					return {};
				}
				auto &w = *r.world;
				int i = h.x(w, 0) < h.x(w, 1) ? 0 : 1;
				++formations;

				if(!dive(r, i))
					return {};
				auto v = copy(src);
				play(*v, r.path);
				st.sim += r.path.size();
				if(!(same(*v, *r.world)))
					return {};
				for(int j : {0, 1})
					if(!free(*v, j, g.f) || g.here(*v, j) != h.to)
						return {};
				return std::move(r.path);
			}
		};
		inline bool Planner::second(Run &r, int i)
		{
			const int j = 1 - i;
			for(int bridge : {78, 54, 93})
				for(int jump : {70, 44, 22, 12, 86})
					for(int air : {10, 12, 14, 8, 17})
						for(int brake : {38, 18, 0})
						{
							if(st.sec() >= stop)
								return false;
							Run pass(r);
							auto &w = *pass.world;
							++st.exp;
							int rise = -1;
							bool jumped = false;
							for(int t = 0; t < 115; ++t)
							{
								auto z = neutral(w);
								z[i].m_Direction = -h.side;
								if(free(w, j, g.f))
									z[j].m_Direction = steer(w, j, h.back + 18.f);
								if(!jumped && h.x(w, i) < h.edge + bridge && tee(w, i)->IsGrounded())
								{
									z[i].m_Jump = 1;
									jumped = true;
								}
								if(rise < 0 && h.x(w, i) < h.opening + jump && tee(w, i)->IsGrounded())
									rise = t;
								if(rise >= 0)
								{
									z[i].m_Jump = t == rise || t == rise + air;
									if(h.x(w, i) < h.opening - brake)
										z[i].m_Direction = 0;
									if(pos(w, i).y < h.shelf + 18)
										Drops::grab(w, i, z[i]);
								}

								if(!tick(pass, z) || !free(w, i, g.f))
									break;
								if(rise >= 0 && t == rise + air)
									++lifts;
								if(core(w, i).HookedPlayer() == w.cid(j))
									++hauls;
								if(g.here(w, j) == h.to)
								{
									for(int k = 0; k < 165; ++k)
									{
										if(free(w, j, g.f))
										{
											r = std::move(pass);
											return true;
										}
										auto p = neutral(w);
										if(distance(pos(w, i), pos(w, j)) < 62.f && tee(w, i)->GetReloadTimer() == 0)
										{
											aim(p[i], pos(w, j) - pos(w, i));
											p[i].m_Fire = cycle(p[i].m_Fire, true);
										}
										if(!tick(pass, p) || g.here(w, j) != h.to || !free(w, i, g.f))
											break;
									}
									break;
								}
							}
						}
			return false;
		}
	}

	// Multeasymap. Each trial runs both characters, including the waiting one.
	// All coordinates below are relative to features of the game/front layers.
	namespace Traverse
	{
		using Duo::core;
		using Duo::Pair;
		using Duo::Path;
		using Duo::pos;
		using Duo::tee;
		using Duo::vel;
		using Duo::World;

		// The standing area under the vertical freeze (106) belongs to room 129.
		enum class Goal
		{
			Room104,
			Room129,
			BeforeTall
		};

		struct Stats
		{
			bool ok = false;
			const char *stage = "entry";
			int leader = -1, at104 = -1, at129 = -1, at61 = -1;
			int trials = 0, simulated = 0, replayed = 0, throughGrabs = 0;
			int ticks = 0;
			vec2 end[2]{};
		};

		namespace detail
		{
			// Locate the through-cut lip under the second ice run. The alternating
			// freeze/unfreeze runs, the wall and the shafts disambiguate it on the map.
			struct Map
			{
				const CCollision &c;
				int lip = -1, floor = -1, wall = -1, top = -1;
				int first = -1, middle = -1, turn = -1;
				int fence = -1, shelf = -1, partition = -1, chute = -1;
				int bridge = -1, pad = -1, field = -1, right = -1, pit = -1;
				int tall = -1, spur = -1;
				int tile(int x, int y) const
				{
					if(x < 0 || y < 0 || x >= c.GetWidth() || y >= c.GetHeight())
						return -1;
					return c.GetTileIndex(y * c.GetWidth() + x);
				}
				bool cut(int x, int y) const
				{
					return tile(x, y) == TILE_NOHOOK && c.GetFrontTileIndex(y * c.GetWidth() + x) == TILE_THROUGH_CUT;
				}
				int find(int x, int y, int step, int type, int limit) const
				{
					for(int n = 0; n < limit; ++n, x += step)
						if(tile(x, y) == type)
							return x;
					return -1;
				}
				bool read()
				{
					for(int y = 13; y + 54 < c.GetHeight() && lip < 0; ++y)
					{
						for(int x = 43; x + 110 < c.GetWidth(); ++x)
						{
							if(!cut(x, y) || !cut(x + 1, y) || !cut(x + 2, y) || tile(x - 1, y) != TILE_SOLID ||
								tile(x + 3, y) != TILE_UNFREEZE || tile(x, y - 1) != TILE_FREEZE || !cut(x + 13, y + 7) || !cut(x + 20, y + 13))
								continue;
							lip = x;
							floor = y;
							break;
						}
					}
					if(lip < 0)
						return false;
					turn = find(lip + 3, floor - 1, 1, TILE_SOLID, 12);
					middle = find(lip, floor - 1, -1, TILE_UNFREEZE, 8);
					if(tile(lip + 3, floor - 1) != TILE_UNFREEZE || turn < 0 || middle < 0)
						return false;
					first = find(middle - 1, floor - 1, -1, 0, 22) + 1;
					if(!first)
						return false;
					wall = find(first - 1, floor - 1, -1, TILE_SOLID, 24);
					if(wall < 1)
						return false;
					while(wall > 1 && tile(wall - 1, floor - 1) == TILE_SOLID)
						--wall;
					top = floor - 1;
					while(top > 1 && tile(wall, top - 1) == TILE_SOLID)
						--top;
					shelf = floor + 7;
					fence = find(turn, shelf, 1, TILE_NOHOOK, 10);
					partition = find(turn, shelf + 6, 1, TILE_NOHOOK, 17);
					if(fence < 0 || partition < 0 || !cut(fence, shelf) || !cut(partition, shelf + 6))
						return false;
					chute = find(partition + 3, shelf, 1, TILE_FREEZE, 9);
					bridge = find(partition, shelf + 41, 1, TILE_UNFREEZE, 23);
					pad = find(partition + 29, shelf + 44, 1, TILE_UNFREEZE, 10);
					field = find(partition + 30, shelf + 39, 1, TILE_FREEZE, 20);
					if(chute < 0 || bridge < 0 || pad < 0 || field < 0)
						return false;
					right = find(field, shelf + 30, 1, 0, 10);
					if(right < 0)
						return false;
					const int gap = find(right + 1, shelf + 27, 1, 0, 6);
					if(gap < 0)
						return false;
					pit = find(gap, shelf + 27, 1, TILE_SOLID, 9);
					tall = shelf + 20;
					spur = find(right + 14, tall, 1, TILE_SOLID, 22);
					return pit > 0 && spur > 0 && find(right, tall - 4, 1, TILE_FREEZE, 24) > 0 && tile(right, tall) == TILE_SOLID &&
					       cut(bridge, shelf + 42) && cut(partition, shelf + 27) && cut(partition + 3, shelf + 28);
				}
				static int stand(int row) { return row * 32 - 15; }
			};

			struct Move
			{
				int dir = 0, jump = 0, hook = 0, ax = 0, ay = -1, hammer = 0;
				bool partner = false;
				Move(int d = 0, int j = 0) : dir(d), jump(j) {}
				static Move line(int d, int x, int y, int j = 0)
				{
					Move a(d, j);
					a.ax = x;
					a.ay = y;
					a.hook = 1;
					return a;
				}
				static Move pull(int d = 0, int j = 0)
				{
					Move a(d, j);
					a.partner = true;
					a.hook = 1;
					return a;
				}
				static Move hit(int d, bool fire)
				{
					Move a(d);
					a.partner = true;
					a.hammer = fire ? 2 : 1;
					return a;
				}
			};

			// Per-tick observables used to compare the accepted branch to a replay of
			// its commands from the caller's untouched root, including all restores.
			using Frame = std::array<int, 40>;
			inline Frame frame(World &w)
			{
				Frame a{};
				int k = 0;
				for(int i : {0, 1})
				{
					auto &s = core(w, i);
					auto *ch = tee(w, i);
					for(int n : {int(s.m_Pos.x), int(s.m_Pos.y), int(s.m_Vel.x * 256), int(s.m_Vel.y * 256),
						    int(s.m_HookState), s.HookedPlayer(), s.m_HookTick, int(s.m_HookPos.x), int(s.m_HookPos.y),
						    s.m_Jumped, s.m_JumpedTotal, ch->m_FreezeTime, int(s.m_IsInFreeze), s.m_ActiveWeapon,
						    ch->GetReloadTimer(), ch->GetAttackTick(), int(ch->m_PrevPos.x), int(ch->m_PrevPos.y),
						    int(ch->IsGrounded()), Duo::mask(w, i)})
						a[k++] = n;
				}
				return a;
			}

			class Run
			{
				Stats &s;
				Map g;
				Duo::Ptr world;
				World &w;
				Path path;
				std::vector<Frame> frames;
				bool valid = true;
				struct Mark
				{
					Duo::Ptr saved;
					size_t n;
				};
				Mark mark() { return {Duo::copy(w), path.size()}; }
				void restore(const Mark &a)
				{
					++s.trials;
					Duo::reset(w, *a.saved);
					path.resize(a.n);
					frames.resize(a.n);
					valid = true;
				}
				int x(int i) { return int(pos(w, i).x); }
				int y(int i) { return int(pos(w, i).y); }
				bool free(int i) { return valid && tee(w, i)->m_FreezeTime == 0 && !core(w, i).m_IsInFreeze; }
				bool resting(int i, int row)
				{
					return valid && free(i) && tee(w, i)->IsGrounded() && std::abs(y(i) - Map::stand(row)) <= 1 && std::abs(vel(w, i).x) < 0.10f;
				}
				bool rightFloor(int i)
				{
					return resting(i, g.floor) && x(i) >= (g.wall + 2) * 32 + 14 && x(i) < g.first * 32 - 22;
				}
				bool beforeTall(int i)
				{
					return resting(i, g.tall) && x(i) >= g.right * 32 + 14 && x(i) <= (g.pit + 4) * 32 - 14;
				}
				bool bottom(int i)
				{
					return resting(i, g.shelf + 45) && x(i) >= g.pad * 32 && x(i) < g.right * 32;
				}
				bool in104(int i)
				{
					return (resting(i, g.shelf + 39) && x(i) > (g.partition + 1) * 32 && x(i) < (g.chute + 3) * 32) ||
					       (resting(i, g.shelf + 36) && x(i) >= (g.chute + 3) * 32 - 14 && x(i) < (g.bridge - 2) * 32 + 10);
				}
				static bool alive(World &v)
				{
					for(int i : {0, 1})
					{
						auto *ch = tee(v, i);
						if(!ch || !std::isfinite(pos(v, i).x) || !std::isfinite(pos(v, i).y) ||
							!std::isfinite(vel(v, i).x) || !std::isfinite(vel(v, i).y) || ch->GameLayerClipped(pos(v, i)))
							return false;
					}
					return true;
				}
				void tick(const Pair &in)
				{
					if(!valid)
						return;
					++s.simulated;
					Duo::applyTick(w, in);
					if(!alive(w))
					{
						valid = false;
						return;
					}
					path.push_back(in);
					frames.push_back(frame(w));
				}
				void step(int i, Move m, Move other = {})
				{
					if(!valid)
						return;
					Pair a = Duo::neutral(w);
					for(int p : {i, 1 - i})
					{
						auto &v = a[p];
						auto &u = p == i ? m : other;
						v.m_Direction = u.dir;
						v.m_Jump = u.jump;
						v.m_Hook = u.hook;
						Duo::aim(v, u.partner ? pos(w, 1 - p) - pos(w, p) : vec2(u.ax, u.ay));
						if(u.hammer)
						{
							if(!Duo::switchTo(w, p, WEAPON_HAMMER, v))
							{
								valid = false;
								return;
							}
							if(u.hammer == 2)
								v.m_Fire = Duo::cycle(tee(w, p)->GetLatestInput().m_Fire, true);
						}
					}
					tick(a);
				}
				void hold(int n, int i = 0, Move m = {}, Move other = {})
				{
					for(int t = 0; t < n && valid; ++t)
						step(i, m, other);
				}
				template<class Stop>
				bool until(int limit, Stop done, int i = 0, Move m = {}, Move other = {})
				{
					for(int t = 0; valid; ++t)
					{
						if(done())
							return true;
						if(t >= limit)
							break;
						step(i, m, other);
					}
					return false;
				}
				// First solve each passage with the partner present. Shorten the wait
				// by running the same commands together, starting from the saved world.
				// Keep a staggered run only if it reaches both original landing spots.
				template<class Lead, class Follow, class Landed>
				bool together(int i, Lead lead, Follow follow, Landed landed, std::initializer_list<int> gaps)
				{
					auto start = mark();
					if(!lead() || !valid)
						return false;
					const int split = int(path.size() - start.n);
					if(!follow() || !valid || !landed())
						return false;
					const vec2 end[2] = {pos(w, 0), pos(w, 1)};
					const Path serial(path.begin() + start.n, path.end());
					auto trial = [&](int gap) {
						restore(start);
						int length = std::max(split, gap + int(serial.size()) - split);
						for(int t = 0; t < length && valid; ++t)
						{
							auto q = Duo::neutral(w);
							if(t < split)
								q[i] = serial[t][i];
							if(t >= gap && t - gap < int(serial.size()) - split)
								q[1 - i] = serial[split + t - gap][1 - i];
							tick(q);
						}
						return valid && pos(w, 0) == end[0] && pos(w, 1) == end[1] && landed();
					};
					for(int gap : gaps)
						if(gap < split && trial(gap))
							return true;
					return trial(split);
				}
				// With no air jump left the corner may be out of reach. Intersect
				// the hook range with the vertical face and allow for body motion
				// during flight. An already extended hook must be released first.
				bool arc(const bool left[2], const int launch[2], const bool spent[2], const int press[2], int margin)
				{
					Move hook[2];
					const int stop = std::max(launch[0], launch[1]) + 65;
					for(int t = 0; t < stop + 45 && valid; ++t)
					{
						Move cmd[2];
						for(int i : {0, 1})
						{
							if(!left[i])
								continue;
							const bool reach = spent[i] && margin > 0;
							if(t == launch[i])
							{
								float dx = float(g.wall * 32 - x(i));
								float dy = float(std::max(1, y(i) - g.top * 32));
								if(reach)
								{
									float length = float(core(w, i).m_Tuning.m_HookLength) - margin;
									if(length <= std::abs(dx))
										return false;
									dy = std::min(dy, std::sqrt(length * length - dx * dx));
								}
								hook[i] = Move::line(1, round_to_int(300.f * dx / dy), -300);
							}
							if(t >= launch[i] && t < launch[i] + (reach ? 33 : 24))
								cmd[i] = hook[i];
							else if(t < stop && x(i) < g.first * 32 - 115)
								cmd[i] = Move(1, t == press[i]);
						}
						step(0, cmd[0], cmd[1]);
						if(valid && t >= stop && rightFloor(0) && rightFloor(1))
							return true;
						if(valid && (y(0) > (g.floor + 4) * 32 || y(1) > (g.floor + 4) * 32))
							break;
					}
					return false;
				}
				bool vault()
				{
					s.stage = "vault";
					bool left[2]{};
					for(int i : {0, 1})
					{
						left[i] = x(i) < (g.wall + 2) * 32;
						if(x(i) < (g.wall - 12) * 32 || x(i) >= g.first * 32 || y(i) < 32 || y(i) > (g.floor + 3) * 32)
							return false;
					}
					auto a = mark();
					if(!left[0] && !left[1])
					{
						for(int brake : {0, 4, 8, 13, 18, 25})
						{
							restore(a);
							for(int t = 0; t < 56; ++t)
							{
								if(rightFloor(0) && rightFloor(1) && t >= 3)
									return true;
								step(0, t < brake ? -1 : 0, t < brake ? -1 : 0);
							}
						}
						return false;
					}
					const int lead = x(0) > x(1) ? 0 : 1;
					// Release a held jump before asking for the next jump edge.
					const int press[2] = {core(w, 0).m_Jumped & 1, core(w, 1).m_Jumped & 1};
					bool spent[2]{};
					int ready[2]{};
					for(int i : {0, 1})
					{
						spent[i] = left[i] && (core(w, i).m_Jumped & 2) && !tee(w, i)->IsGrounded();
						ready[i] = core(w, i).m_HookState == HOOK_IDLE ? 0 : 1;
					}
					if(spent[0] || spent[1])
					{
						for(int delay : {0, 2, 4, 7})
							for(int margin : {31, 20, 38, 48, 24})
							{
								int launch[2]{};
								for(int i : {0, 1})
									if(left[i])
										launch[i] = spent[i] ? ready[i] + (i == lead ? 0 : delay) : 19 + press[i] + delay;
								restore(a);
								if(arc(left, launch, spent, press, margin))
									return true;
							}
					}
					for(int delay : {18, 22, 14, 10, 24, 6, 16, 20, 26, 12, 8, 28, 4, 0})
					{
						for(int offset : {-3, 0, 4, -5, 7, -9, 10})
						{
							int start[2] = {delay + 1 + press[0], delay + 1 + press[1]};
							if(left[0] && left[1])
								start[lead] += offset;
							else if(offset != 0)
								continue;
							if(start[0] <= press[0] || start[1] <= press[1])
								continue;
							restore(a);
							if(arc(left, start, spent, press, 0))
								return true;
						}
					}
					return false;
				}
				bool ice(int i)
				{
					s.stage = "25-28";
					auto a = mark();
					for(int shift : {0, 8, -8, 15, -14, 21, -20})
						for(int tilt : {-50, -40, -30, -60, -20})
						{
							restore(a);
							if(!until(65, [&] { return x(i) >= g.first * 32 - 35 + shift; }, i, 1))
								continue;
							step(i, {1, 1});
							hold(7, i, 1);
							hold(8, i, Move::line(1, 300, tilt));
							if(!until(40, [&] { return x(i) >= (g.middle + 1) * 32 - 26 && free(i) && tee(w, i)->IsGrounded(); }, i, 1))
								continue;
							if(x(i) >= (g.middle + 1) * 32 + 7)
								continue;
							auto mid = mark();
							for(int late : {0, 1, 2})
							{
								if(late)
									restore(mid);
								hold(late, i, 1);
								step(i, {1, 1});
								hold(19, i, Move::line(1, 300, -30));
								if(until(36, [&] { return x(i) == g.turn * 32 - 15 && resting(i, g.floor); }, i, 1))
									return true;
							}
						}
					return false;
				}
				bool slip(int i, bool first)
				{
					s.stage = "28-47";
					// Enter the two-tile slit and pull left once the body has cleared the lip.
					if(!until(39, [&] { return y(i) >= g.floor * 32 + 73; }, i, -1))
						return false;
					step(i, Move::line(-1, -100, -15, 1));
					hold(15, i, Move::line(-1, -100, -15));
					if(!until(41, [&] { return x(i) >= (g.lip - 1) * 32 + 8 && tee(w, i)->IsGrounded(); }, i, 1))
						return false;
					step(i, {1, 1});
					hold(12, i, 1);
					step(i, {1, 1});
					if(first)
					{
						return until(100, [&] { return x(i) == (g.fence + 10) * 32 - 15 && y(i) == Map::stand(g.shelf + 5) && !free(i); }, i, 1);
					}
					if(!until(37, [&] { return x(i) >= g.fence * 32 - 60; }, i, 1))
						return false;
					hold(33);
					return resting(i, g.shelf) && std::abs(x(i) - g.fence * 32 - 22) <= 14;
				}
				bool upper()
				{
					if(!vault())
						return false;
					const int l = x(0) > x(1) ? 0 : 1, r = 1 - l;
					s.leader = l;
					return together(l, [&] { return ice(l) && slip(l, true); }, [&] { return ice(r) && slip(r, false); }, [&] { return resting(r, g.shelf) && x(l) == (g.fence + 10) * 32 - 15 && y(l) == Map::stand(g.shelf + 5) && !free(l); }, {16, 28, 48, 72, 96});
				}
				bool descend(int l)
				{
					const int r = 1 - l;
					s.stage = "47-62";
					if(!until(26, [&] { return x(l) <= g.partition * 32 - 44; }, r, Move::pull()))
						return false;
					hold(44);
					if(!resting(l, g.shelf + 11) || !resting(r, g.shelf))
						return false;
					hold(10, l, 1, 1);
					step(l, {1, 1}, 1);
					hold(2, l, 1, 1);
					step(l, 1, {1, 1});
					if(!until(23, [&] { return x(r) >= (g.partition + 2) * 32 - 7; }, l, 1, 1))
						return false;
					hold(30, l, 1);
					hold(32);
					if(!resting(l, g.shelf + 11) || free(r) || y(r) != Map::stand(g.shelf + 11))
						return false;
					s.stage = "62-86";
					if(!until(63, [&] { return x(r) <= (g.partition + 2) * 32 + 54; }, l, Move::pull()))
						return false;
					hold(45);
					if(!resting(r, g.shelf + 17))
						return false;
					hold(14, l, -1);
					hold(3, l, 1);
					hold(30, r, Move::pull());
					hold(25);
					if(!resting(l, g.shelf + 23))
						return false;
					hold(29, r, 1);
					hold(31, l, Move::pull(), 1);
					hold(30);
					if(!resting(r, g.shelf + 28))
						return false;
					s.stage = "86-104";
					hold(13, l, -1);
					hold(8, l, 1);
					// The initial landing speed decays rapidly on the last ledge. Only
					// project once the centre is within one tile of the through cut.
					if(!until(49, [&] { return x(l) >= g.partition * 32 - 31 && x(l) + 6 * vel(w, l).x >= g.partition * 32 - 16 && y(l) >= Map::stand(g.shelf + 28); }, l, 1, Move::pull()))
						return false;
					hold(25, r, Move::pull(1));
					hold(57);
					return in104(l) && in104(r);
				}

				bool ledge(int i, int stop)
				{
					s.stage = "104-148";
					if(y(i) >= (g.shelf + 38) * 32)
					{
						if(x(i) < (g.chute - 3) * 32)
						{
							if(!until(30, [&] { return x(i) >= (g.chute - 3) * 32; }, i, 1))
								return false;
							hold(12);
						}
						step(i, {1, 1});
						if(!until(52, [&] { return x(i) >= (g.bridge - 5) * 32 + 14; }, i, 1))
							return false;
						hold(27);
					}
					if(!valid)
						return false;
					if(x(i) > (g.bridge - 3) * 32 + 8)
					{
						hold(10, i, -1);
						hold(14);
					}
					if(!valid)
						return false;
					auto a = mark();
					for(int offset : {12, 19, 6, 25, 0, 30})
					{
						restore(a);
						if(!until(44, [&] { return x(i) >= g.bridge * 32 + offset; }, i, 1))
							continue;
						hold(23, i, -1);
						hold(15);
						if(resting(i, g.shelf + 42) && x(i) >= g.bridge * 32 && x(i) < (g.bridge + 2) * 32)
							break;
					}
					if(!resting(i, g.shelf + 42) || x(i) < g.bridge * 32 || x(i) >= (g.bridge + 2) * 32)
						return false;
					s.stage = "148-129";
					hold(4, i, 1);
					step(i, {1, 1});
					if(!until(50, [&] { return x(i) >= (g.bridge + 10) * 32 - 6 && free(i) && tee(w, i)->IsGrounded(); }, i, 1))
						return false;
					step(i, {1, 1});
					if(!until(96, [&] { return x(i) >= stop - 10 && free(i); }, i, 1))
						return false;
					hold(17);
					return bottom(i);
				}
				bool bridges()
				{
					int a = x(0) > x(1) ? 0 : 1;
					int stop = (g.field - 3) * 32 + 11;
					return together(a, [&] { return ledge(a, stop); }, [&] { return ledge(1 - a, stop - 86); }, [&] { return bottom(0) && bottom(1); }, {0, 18, 35, 60});
				}
				bool field(int a)
				{
					s.stage = "106-launch";
					int b = 1 - a;
					const int base = (g.field - 3) * 32;
					if(x(a) < base - 5 || x(a) > base + 37)
					{
						int d = x(a) < base ? 1 : -1;
						if(!until(64, [&] { return d * (x(a) - base - 13) >= -10; }, a, d))
							return false;
						hold(15);
					}
					if(!valid)
						return false;
					if(x(a) - x(b) < 72)
					{
						hold(6, b, -1);
						hold(16);
					}
					if(!valid)
						return false;
					if(x(a) - x(b) > 108)
					{
						if(!until(70, [&] { return x(a) - x(b) <= 105; }, b, 1))
							return false;
						hold(16);
					}
					hold(8, b, Move::hit(0, false));
					if(!valid || core(w, b).m_ActiveWeapon != WEAPON_HAMMER)
						return false;
					auto launch = mark();
					// At full speed the rear tee can travel ten pixels per tick. Try
					// a wider spacing before the two bodies can repel each other.
					for(int spacing : {58, 42, 48, 39, 34, 52, 29})
						for(int lag : {1, 2, 3})
							for(int run : {2, 3, 1, 4})
							{
								restore(launch);
								if(!until(15, [&] { return x(a) - x(b) <= spacing; }, b, 1))
									continue;
								hold(run, a, 1, 1);
								step(a, {1, 1}, 1);
								hold(lag - 1, a, 1, 1);
								step(a, 1, {1, 1});
								step(a, 1, Move::hit(1, true));
								hold(73, a, 1);
								if(!valid || y(a) != Map::stand(g.shelf + 31) || x(a) < g.right * 32 + 9 || !bottom(b))
									continue;
								if(!until(32, [&] { return x(b) <= g.field * 32 - 18; }, a, 1, -1))
									continue;
								if(!until(145, [&] { return resting(a, g.shelf + 31) && x(a) == (g.right + 1) * 32 - 15 && bottom(b); }, a, 1))
									continue;
								if(x(b) >= g.field * 32 - 51 && x(b) <= g.field * 32 - 10)
									return true;
							}
					return false;
				}
				bool lift(int a)
				{
					s.stage = "106-pull";
					int b = 1 - a;
					step(b, {0, 1});
					hold(7);
					step(b, {1, 1});
					hold(15, b, 1);
					if(!valid)
						return false;
					auto start = mark();
					for(int delay : {21, 23, 19, 22, 20, 17, 24})
					{
						restore(start);
						hold(delay, a, Move::pull(1), 1);
						step(a, Move::pull(1, 1));
						hold(45, a, Move::pull(1));
						if(until(165, [&] { return resting(a, g.shelf + 38) && x(a) == g.pit * 32 - 15 &&
									   resting(b, g.shelf + 31) && x(b) == (g.right + 1) * 32 - 15; }, a, 1))
							return true;
					}
					return false;
				}
				bool bypass(int i, bool low)
				{
					s.stage = low ? "61-pit" : "61-niche";
					if(low)
					{
						step(i, {0, 1});
						hold(19);
						step(i, {0, 1});
						hold(65, i, Move::line(1, 0, -1));
					}
					else
					{
						step(i, {1, 1});
						hold(13, i, 1);
						step(i, {1, 1});
					}
					// The underside of the middle overhang is reachable from a strip
					// half a tile wide. Brake on the floor and verify the new alignment.
					const int shaft = (g.spur - 2) * 32 + 16;
					if(!until(155, [&] { return x(i) >= shaft - 10 && y(i) >= Map::stand(g.shelf + 45) - 1; }, i, 1))
						return false;
					hold(17);
					if(!resting(i, g.shelf + 45) || x(i) < shaft || x(i) >= shaft + 16)
						return false;
					s.stage = "61-ascent";
					step(i, {0, 1});
					hold(26);
					step(i, {0, 1});
					hold(22);
					hold(50, i, Move::line(0, 0, -1));
					if(!valid || y(i) > (g.tall + 5) * 32 || core(w, i).m_HookState != HOOK_GRABBED)
						return false;
					hold(18, i, Move::line(1, 0, -1));
					hold(15, i, 1);
					hold(8, i, Move::line(1, 25, -100));
					if(!valid)
						return false;
					s.stage = "61-return";
					auto jump = mark();
					for(int delay : {49, 50, 52, 65, 62, 48, 51, 53})
					{
						restore(jump);
						hold(delay, i, -1);
						step(i, {-1, 1});
						if(delay >= 60)
						{
							hold(16, i, -1);
							step(i, {-1, 1});
						}
						const int stop = (g.right + (low ? 4 : 7)) * 32 + 16;
						if(!until(95, [&] { return x(i) <= stop + 10 && y(i) <= Map::stand(g.tall) + 1; }, i, -1))
							continue;
						hold(15);
						if(beforeTall(i) && std::abs(x(i) - stop) <= 18)
							return true;
					}
					return false;
				}
				bool verify(const World &root)
				{
					s.stage = "replay";
					auto r = Duo::copy(root);
					for(size_t t = 0; t < path.size(); ++t)
					{
						int prev[2] = {core(*r, 0).HookedPlayer(), core(*r, 1).HookedPlayer()};
						Duo::applyTick(*r, path[t]);
						if(!alive(*r) || frame(*r) != frames[t])
							return false;
						++s.replayed;
						for(int i : {0, 1})
							if(prev[i] < 0 && core(*r, i).HookedPlayer() == r->cid(1 - i))
							{
								vec2 p = pos(*r, i), d = pos(*r, 1 - i) - p;
								for(int k = 1; k < 64; ++k)
								{
									vec2 v = p + d * (k / 64.f);
									if(g.cut(int(v.x) / 32, int(v.y) / 32))
									{
										++s.throughGrabs;
										break;
									}
								}
							}
					}
					return r->GameTick() == root.GameTick() + int(path.size());
				}

			public:
				Run(const World &root, Stats &out) : s(out), g{*root.Collision()}, world(Duo::copy(root)), w(*world) {}
				Path execute(const World &root, Goal goal)
				{
					if(!alive(w) || !g.read())
						return {};
					if(goal == Goal::BeforeTall && beforeTall(0) && beforeTall(1))
					{
						s.at61 = 0;
						s.ok = true;
						s.stage = "done";
						for(int i : {0, 1})
							s.end[i] = pos(w, i);
						return {};
					}
					bool atBottom = bottom(0) && bottom(1);
					if(!atBottom && (!in104(0) || !in104(1)))
					{
						if(x(0) >= (g.partition - 2) * 32 && x(1) >= (g.partition - 2) * 32)
						{
							hold(32);
							atBottom = bottom(0) && bottom(1);
							if(!atBottom && (!in104(0) || !in104(1)))
								return {};
						}
						else if(!upper() || !descend(s.leader))
							return {};
					}
					if(atBottom && goal == Goal::Room104)
						return {};
					if(!atBottom)
					{
						s.at104 = int(path.size());
						if(goal != Goal::Room104 && !bridges())
							return {};
					}
					if(goal != Goal::Room104)
					{
						s.at129 = int(path.size());
						if(goal == Goal::BeforeTall)
						{
							int a = x(0) > x(1) ? 0 : 1;
							if(!field(a) || !lift(a))
								return {};
							if(!together(a, [&] { return bypass(a, true); }, [&] { return bypass(1 - a, false); }, [&] { return beforeTall(0) && beforeTall(1); }, {104, 120, 140, 180}))
								return {};
							s.at61 = int(path.size());
						}
					}
					if(!valid || !verify(root))
						return {};
					s.ok = true;
					s.stage = "done";
					s.ticks = int(path.size());
					for(int i : {0, 1})
						s.end[i] = pos(w, i);
					return std::move(path);
				}
			};
		} // namespace detail

		// The input world remains owned by the caller. On failure no prefix escapes.
		// An empty success means the requested stage was already reached.
		inline Path plan(const World &root, Stats &out, Goal stop = Goal::BeforeTall)
		{
			out = Stats{};
			if(!root.Collision() || root.GameTick() > std::numeric_limits<int>::max() - 10000)
				return {};
			return detail::Run(root, out).execute(root, stop);
		}
	} // namespace Traverse

	namespace Summit
	{
		using namespace Duo;
		using Rooms::Map;
		using Route::Stat;

		inline bool ready(World &w, const Map &g, int i, int room)
		{
			return g.here(w, i) == room && Chimney::freeControl(w, i);
		}

		inline bool both(World &w, const Map &g, int room)
		{
			return ready(w, g, 0, room) && ready(w, g, 1, room);
		}

		// The tee updated last must enter the falling turn first. That way its
		// partner's collision gives it the last pixel of travel into the side pocket.
		inline int turnLeader(World &w)
		{
			for(auto *e = w.FindFirst(World::ENTTYPE_CHARACTER); e; e = e->TypeNext())
			{
				if(e == tee(w, 1))
					return 0;
				if(e == tee(w, 0))
					return 1;
			}
			return 0;
		}

		inline int steer(World &w, int i, float x)
		{
			float v = vel(w, i).x;
			float distance = x - pos(w, i).x;
			if(!tee(w, i)->IsGrounded())
				distance -= v * std::abs(v) * .33f;
			return Chimney::steer(distance, v);
		}

		struct Run
		{
			const Map &g;
			Stat &s;
			double stop;
			bool verbose = false;
			bool time() const { return s.sec() < stop; }
			bool step(World &w, Path &p, const Pair &u) const
			{
				if(!time())
					return false;
				applyTick(w, u);
				++s.sim;
				p.push_back(u);
				for(int i : {0, 1})
				{
					if(!tee(w, i))
						return false;
					auto x = pos(w, i);
					if(!std::isfinite(x.x) || !std::isfinite(x.y) || g.here(x) < 0 || g.f.tele[g.f.at(x)])
						return false;
					s.catchCount += core(w, i).HookedPlayer() == w.cid(1 - i);
					s.frozen += !Route::available(w, i);
				}
				return true;
			}
		};
	}

	namespace Summit
	{
		struct Hole
		{
			int from = -1, ice = -1, to = -1;
			float x = 0, lip = 0, base = 0;
			static Hole find(const Map &g, int from)
			{
				if(from < 0 || g.a[from].kind != 1)
					return {};
				for(int ice : g.shortcuts(from))
				{
					if(g.a[ice].cells.size() != 1)
						continue;
					int k = g.a[ice].cells.front(), w = g.f.w;
					if(k < w || k + w >= int(g.ids.size()) || k % w == 0 || k % w == w - 1 || g.ids[k + w] != from || !g.f.wall[k + 1] || !g.f.wall[k - 1])
						continue;
					int to = g.ids[k - w];
					if(to < 0 || to == from || g.a[to].kind != 1)
						continue;
					int b = k + w;
					while(b < int(g.ids.size()) && g.ids[b] == from)
						b += w;
					if(b >= int(g.ids.size()) || !g.f.wall[b] || b - k != 6 * w)
						continue;
					return {from, ice, to, g.f.center(k).x, k / w * 32.f - 15, b / w * 32.f - 15};
				}
				return {};
			}
		};

		inline void park(World &w, int i, float x, Input &u)
		{
			u.m_Direction = steer(w, i, x);
			if(tee(w, i)->IsGrounded() && std::abs(vel(w, i).x) < .15f && std::abs(x - pos(w, i).x) >= 2)
				u.m_Direction = Team::sign(x - pos(w, i).x);
		}

		struct Thread : Run
		{
			Hole h;
			bool launch(World &w, int i, Path &p, float wait, int desired) const
			{
				int j = 1 - i;
				for(int t = 0; t <= 165; ++t)
				{
					if(t >= 165 || !ready(w, g, i, h.from))
						return false;
					float d = pos(w, i).x - h.x;
					if(tee(w, i)->IsGrounded() && pos(w, i).y == h.base && std::abs(d + .5f) < 2 && std::abs(vel(w, i).x) < .045f && !(core(w, i).m_Jumped & 1))
						break;
					auto u = neutral(w);
					park(w, i, h.x - .5f, u[i]);
					park(w, j, wait, u[j]);
					// An airborne tee can still recover just above the previous shaft.
					// Walking alone hits the vertical edge under the lip and falls back.
					for(int actor : {i, j})
					{
						const auto &c = core(w, actor);
						if(c.m_Pos.y >= h.base - 4 && c.m_Vel.y >= 0 && !(c.m_Jumped & 3) &&
							!tee(w, actor)->IsGrounded() && ready(w, g, actor, h.from))
							u[actor].m_Jump = 1;
					}
					if(!step(w, p, u))
						return false;
				}

				int other = g.here(w, j);
				auto hold = copy(w);
				auto n = p.size();
				int near = pos(w, i).x < h.x ? 1 : -1;
				if(!desired)
					desired = near;
				// A centred launch and a launch from either edge have different
				// successful hook angles. Try the common angles on both sides first.
				const int typical = pos(w, i).x == h.x || pos(w, i).x == h.x - 1 ? 15 : 0;
				for(int pass : {0, 1})
					for(int side : {desired, -desired})
						for(int slope : {typical, 15 - typical, 7, -7, 10, -10, 20, -20, -15, 3, -3, 5, -5})
						{
							if((pass == 0) != (slope == 0 || slope == 15 || slope == 7))
								continue;
							for(int air : {10, 0, 11, 9})
							{
								if(!time())
									return false;
								++s.exp;
								reset(w, *hold);
								p.resize(n);
								for(int t = 0; t < 68; t++)
								{
									auto u = neutral(w);
									auto &v = u[i];
									park(w, j, wait, u[j]);
									if(Route::available(w, i))
									{
										v.m_Hook = 1;
										aim(v, {-float(slope) * side, -100});
										v.m_Jump = t == 0 || t == air;
										if(g.here(w, i) == h.ice)
											v.m_Direction = side;
									}
									if(!step(w, p, u) || g.here(w, j) != other)
										break;
									float y = pos(w, i).y - h.lip;
									if(t >= 17 && y > 0)
										break;
									if(t >= 17 && side * (pos(w, i).x - h.x) < 3 && side * vel(w, i).x < .49f)
										break;
									if(y == 0 && tee(w, i)->IsGrounded() && vel(w, i).y == 0 && g.here(w, i) == h.to)
									{
										return true;
									}
								}
							}
						}
				return false;
			}
			bool climb(World &w, Path &p, bool beforeTurn = false) const
			{
				int a = std::abs(pos(w, 1).x - h.x) < std::abs(pos(w, 0).x - h.x);
				int b = 1 - a;
				int side = pos(w, b).x < h.x ? -1 : 1;
				int landing = beforeTurn ? (a == turnLeader(w) ? -1 : 1) : 0;
				if(!launch(w, a, p, h.x + side * 58, landing))
					return false;
				int inland = Team::sign(pos(w, a).x - h.x);
				while(tee(w, a)->m_FreezeTime > 9)
				{
					auto u = neutral(w);
					park(w, b, h.x - .5f, u[b]);
					if(!step(w, p, u) || g.here(w, a) != h.to)
						return false;
				}
				if(!launch(w, b, p, h.x + inland * 83, -inland))
					return false;
				for(int t = 0; t < 165 && !both(w, g, h.to); ++t)
				{
					auto u = neutral(w);
					if(!step(w, p, u) || g.here(w, a) != h.to || g.here(w, b) != h.to)
						return false;
				}
				return both(w, g, h.to);
			}
		};
	}

	namespace Summit
	{
		struct Bend
		{
			int from = -1, ice = -1, to = -1;
			float edge = 0, end = 0, base = 0, top = 0, left = 0;
			static Bend find(const Map &g, int from)
			{
				if(from < 0 || g.a[from].kind != 1)
					return {};
				const auto &f = g.f;
				for(int ice : g.shortcuts(from))
				{
					auto &a = g.a[ice];
					int w = f.w;
					if(a.lx < 1 || a.rx + 1 >= w || a.ty < 2 || a.rx - a.lx < 2 || a.by - a.ty < 6 || int(a.cells.size()) != (a.rx - a.lx + 1) * (a.by - a.ty + 1))
						continue;
					int k = a.by * w + a.lx - 1, m = (a.ty + 1) * w + a.rx + 1;
					if(k < 0 || k + 2 * w >= int(g.ids.size()) || g.ids[k] < 0 || g.ids[m] != from || !f.wall[m + w] || !f.thaw[k + 2 * w])
						continue;
					return {from, ice, g.ids[k], (a.rx + 1) * 32.f, (a.by + 3) * 32.f - 15, (a.ty + 2) * 32.f - 15, a.ty * 32.f, a.lx * 32.f};
				}
				return {};
			}
		};
		struct Chute : Run
		{
			Bend d;
			bool approach(World &w, Path &p, float gap = 0) const
			{
				auto &a = g.a[d.ice];
				int r = a.ty - 2, x = a.lx;
				while(x > 1 && g.f.wall[r * g.f.w + x - 1])
					--x;
				float approach = x * 32.f;
				int front = pos(w, 1).x > pos(w, 0).x;
				bool jumped[] = {false, false};
				for(int t = 0; t < 300; ++t)
				{
					auto u = neutral(w);
					bool done = true;
					for(int i : {0, 1})
					{
						float goal = d.edge + (i == front ? 216 : 75);
						u[i].m_Direction = steer(w, i, goal);
						if(!t && pos(w, i).x < gap - 32 && tee(w, i)->IsGrounded())
							u[i].m_Jump = 1;
						if(!jumped[i] && pos(w, i).x > approach - 200 && pos(w, i).x < approach && tee(w, i)->IsGrounded())
						{
							u[i].m_Jump = 1;
							jumped[i] = true;
						}
						if(jumped[i] && pos(w, i).x < approach && pos(w, i).y > r * 32.f - 50 && vel(w, i).y > 0 && !(core(w, i).m_Jumped & 3))
							u[i].m_Jump = 1;
						if(pos(w, i).y != d.base || std::abs(pos(w, i).x - goal) > 5 || std::abs(vel(w, i).x) > .2f)
							done = false;
					}
					if(done)
						return true;
					if(!step(w, p, u) || !both(w, g, d.from))
						return false;
				}
				return false;
			}
			bool probe(World &w, Path &p, int i, int delay, int angle, int start, int jump) const
			{
				int j = 1 - i;
				int drop = -1;
				bool hit = false;
				for(int t = 0; t < 137; ++t)
				{
					auto u = neutral(w);
					auto &v = u[i];
					if(g.here(w, j) == d.to && pos(w, j).y >= d.end - 2)
						u[j].m_Direction = steer(w, j, d.left + 125);
					if(g.here(w, i) == d.from)
					{
						if(pos(w, i).x <= d.edge + start && drop < 0)
							drop = t;
						v.m_Direction = -1;
						if(angle && drop >= 0 && t - drop >= delay)
						{
							v.m_Hook = 1;
							aim(v, {-100, (float)angle});
						}
						v.m_Jump = jump && drop == t;
					}
					if(!step(w, p, u))
						return false;

					if(g.here(w, i) == d.ice)
						hit = true;
					if(hit && ready(w, g, i, d.to) && pos(w, i).y >= d.end - 2)
						return true;
					if(pos(w, i).y > d.end + 3 || (hit && pos(w, i).x > d.left + 2 && std::abs(vel(w, i).x) < .49f) || (hit && pos(w, i).y >= d.end - 64 && pos(w, i).x > d.left - 14 && std::abs(vel(w, i).x) < 1.f))
						return false;
				}
				return false;
			}
			bool down(World &w, Path &p) const
			{
				int first = pos(w, 1).x < pos(w, 0).x;
				for(int i : {first, 1 - first})
				{
					auto top = copy(w);
					auto n = p.size();
					bool crossed = false;
					for(int angle : {0, 20, 10, 15, 25, 30, 35, 40, 50, 60, 80, 100, 130, 160, 200, -10, -20, -30, -40})
					{
						for(int start : {24, 15, 6, 34, 44, 54, 64, 74, 84, 94, 106, 116, 126, 136})
						{
							for(int delay : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 22, 24, 26, 28, 30})
							{
								if(!angle && delay > 0)
									break;
								if(!time())
									return false;
								++s.exp;
								reset(w, *top);
								p.resize(n);
								Chute test = *this;
								test.verbose = verbose && s.exp < 2;
								if(test.probe(w, p, i, delay, angle, start, 1))
								{
									crossed = true;

									break;
								}
							}
							if(crossed)
								break;
						}
						if(crossed)
							break;
					}
					if(!crossed)
						return false;
					for(int k = 0; k < 21; ++k)
					{
						auto u = neutral(w);
						u[i].m_Direction = steer(w, i, d.left + (i == first ? 180 : 70));
						if(!step(w, p, u))
							return false;
					}
				}
				return both(w, g, d.to);
			}
		};
	}

	namespace Summit
	{
		struct Descent : Chute
		{
			// A one-pixel difference changes the side of the corner the tee hits. Only
			// try short taps on the flat floor, letting ground friction stop both tees.
			bool lineUp(World &w, Path &p, int i, float x) const
			{
				auto settled = [&]() { return pos(w, i).x == x && pos(w, i).y == d.base && std::abs(vel(w, i).x) < .005f; };
				if(settled())
					return true;
				auto root = copy(w);
				auto n = p.size();
				int side = pos(w, i).x < x ? 1 : -1;
				// The two most frequent offsets are one or two pixels. A final
				// counter-tap after a short coast reaches them without a long search.
				for(int coast : {3, 0, 1, 2, 4})
				{
					++s.exp;
					reset(w, *root);
					p.resize(n);
					for(int t = 0; t < coast + 13; t++)
					{
						auto u = neutral(w);
						u[i].m_Direction = t == 0 ? side : t == coast + 1 ? -side :
												    0;
						if(!step(w, p, u) || !both(w, g, d.from))
							return false;
						if(settled())
							return true;
						if(t > coast && pos(w, i).x != x && std::abs(vel(w, i).x) < .5f)
							break;
					}
				}
				for(int count = 1; count <= 5; ++count)
				{
					int end = 1;
					for(int k = 1; k < count; ++k)
						end *= 3;
					for(int pattern = 0; pattern < end * 2; ++pattern)
					{
						if(!time())
							return false;
						++s.exp;
						reset(w, *root);
						p.resize(n);
						int code = pattern / 2;
						for(int t = 0; t < count + 12; t++)
						{
							auto u = neutral(w);
							if(t == 0)
								u[i].m_Direction = pattern % 2 ? -side : side;
							else if(t < count)
							{
								u[i].m_Direction = code % 3 - 1;
								code /= 3;
							}
							if(!step(w, p, u) || !both(w, g, d.from))
								return false;
							if(settled())
								return true;
							if(t >= count && pos(w, i).x != x && ((pos(w, i).x - x) * vel(w, i).x > 0 || std::abs(vel(w, i).x) < .5f))
								break;
						}
					}
				}
				return false;
			}

			bool fall(World &w, Path &p, int lead, int tilt) const
			{
				int turn = -1, launch = -1;
				for(int t = 0; t < 165; ++t)
				{
					auto u = neutral(w);
					auto &a = u[lead];
					auto &b = u[1 - lead];
					if(turn < 0 && vel(w, lead).y > 0 && pos(w, lead).y >= d.top - 100)
						turn = t;
					if(turn < 0)
						a.m_Jump = t == 0 || t == 25;
					else
					{
						// Swing on the way down, then release before brushing the lip.
						int k = t - turn;
						if(Route::available(w, lead))
						{
							a.m_Direction = -1;
							a.m_Hook = k >= 2 && k < 8;
							if(a.m_Hook)
								aim(a, {d.edge - pos(w, lead).x, d.top - 60 - pos(w, lead).y});
						}
						if(launch < 0 && pos(w, 1 - lead).x <= d.edge + 35)
							launch = t;
						if(Route::available(w, 1 - lead))
						{
							b.m_Jump = launch == t;
							b.m_Direction = launch < 0 || t >= launch + 6 ? -1 : 0;
							if(launch >= 0 && t > launch)
							{
								b.m_Hook = 1;
								aim(b, {-100, float(tilt)});
							}
						}
					}
					if(!step(w, p, u))
						return false;
					if(g.here(w, lead) == d.to && pos(w, lead).y > d.end - 98)
					{
						for(int k = 0; k < 161 && !ready(w, g, lead, d.to); k++)
							if(!step(w, p, neutral(w)) || g.here(w, lead) != d.to)
								return false;
						return ready(w, g, lead, d.to);
					}
					if(turn >= 0 && t == turn + 38 && pos(w, lead).x > d.left + 7)
						return false;
					if(launch >= 0 && t > launch + 55)
						return false;
				}
				return false;
			}

			bool pull(World &w, Path &p, int i, int hit) const
			{
				int j = 1 - i;
				for(int t = 0; t < 220; t++)
				{
					auto u = neutral(w);
					auto &a = u[i];
					auto &b = u[j];
					a.m_Direction = t < 32 ? -1 : steer(w, i, d.edge + 150);
					if(t < 33)
					{
						a.m_Hook = 1;
						aim(a, pos(w, j) - pos(w, i));
						if(!switchTo(w, i, WEAPON_HAMMER, a))
							return false;
						if(t == hit)
							a.m_Fire = cycle(a.m_Fire, true);
					}
					// The hit lifts the follower off the ice. While airborne it keeps
					// enough horizontal momentum from the hook to slide over the rim.
					b.m_Direction = pos(w, j).y < d.end - 4 ? -1 : 1;
					if(!step(w, p, u) || g.here(w, i) != d.to)
						return false;
					if(t > 33 && g.here(w, j) != d.to)
						return false;
					if(pos(w, j).y >= d.end - 4 && both(w, g, d.to))
						return true;
				}
				return false;
			}

			bool down(World &w, Path &p) const
			{
				int i = turnLeader(w);
				if(pos(w, i).x > pos(w, 1 - i).x)
				{
					for(int t = 0; t < 100; t++)
					{
						if(pos(w, i).y == d.base && std::abs(pos(w, i).x - d.edge - 75) < 4 && std::abs(pos(w, 1 - i).x - d.edge - 216) < 4 &&
							std::abs(vel(w, i).x) < .2f && std::abs(vel(w, 1 - i).x) < .2f)
							break;
						auto u = neutral(w);
						u[i].m_Jump = t == 0;
						u[i].m_Direction = steer(w, i, d.edge + 75);
						u[1 - i].m_Direction = steer(w, 1 - i, d.edge + 216);
						if(!step(w, p, u) || !both(w, g, d.from) || t == 99)
							return false;
					}
				}
				for(int k = 0; k < 10; ++k)
					if(!step(w, p, neutral(w)))
						return false;
				if(!lineUp(w, p, i, d.edge + 75) || !lineUp(w, p, 1 - i, d.edge + 216))
					return false;

				auto root = copy(w);
				auto n = p.size();
				for(int tilt : {70, 69, 71, 68, 72, 67, 73, 65, 75})
				{
					if(!time())
						return false;
					++s.exp;
					reset(w, *root);
					p.resize(n);
					bool ok = fall(w, p, i, tilt);

					if(!ok)
						continue;
					auto grip = copy(w);
					auto m = p.size();
					for(int hit : {12, 11, 10, 9, 8, 13, 14})
					{
						if(!time())
							return false;
						++s.exp;
						reset(w, *grip);
						p.resize(m);
						if(pull(w, p, i, hit))
						{
							++s.shots;
							return true;
						}
					}
				}
				return false;
			}
		};
	}

	namespace Summit
	{
		struct Vent
		{
			int from = -1, ice = -1, to = -1;
			float x = 0, base = 0, top = 0, low = 0, floor = 0, exit = 0;
			static Vent find(const Map &g, int from)
			{
				if(from < 0 || g.a[from].kind != 1)
					return {};
				auto &f = g.f;
				for(int ice : g.shortcuts(from))
				{
					const auto &a = g.a[ice];
					int col = (a.lx + a.rx + 1) / 2;
					int t = (a.ty - 1) * f.w + col, b = (a.by + 1) * f.w + col;
					if(a.ty < 2 || a.by + 2 >= f.h || a.rx - a.lx < 3 || a.by - a.ty < 2 || !f.thaw[t] || g.ids[b] != from)
						continue;
					int lo = b, hi = t;
					while(lo < int(g.ids.size()) && g.ids[lo] == from)
						lo += f.w;
					while(hi >= 0 && g.ids[hi] == g.ids[t])
						hi -= f.w;
					if(lo >= int(g.ids.size()) || hi < 0 || !f.wall[lo] || !f.wall[hi])
						continue;
					int row = hi / f.w + 1;
					int x = col;
					while(x < f.w && g.ids[row * f.w + x] == g.ids[t])
						++x;
					if(x - col < 5)
						continue;
					return {from, ice, g.ids[t], 32.f * col, lo / f.w * 32.f - 15, a.ty * 32.f, (a.by + 1) * 32.f, (row + 3) * 32.f - 15, (col + 6) * 32.f};
				}
				return {};
			}
		};
		struct Up : Run
		{
			Vent v;
			bool rise(World &w, Path &p, int i, int hook, int air, int angle, bool debug = false) const
			{
				int broke = -1;
				for(int t = 0; t < 104; t++)
				{
					auto u = neutral(w);
					auto &a = u[i];
					auto &c = core(w, i);
					if(broke < 0)
					{
						a.m_Jump = t == 0 || t == air;
						a.m_Hook = t >= hook;
						aim(a, {float(angle), -100});
						if(pos(w, i).y > v.low && t > 37)
							return false;
					}
					else
					{
						a.m_Direction = steer(w, i, v.exit);
						if(pos(w, i).x < v.x + 94 && pos(w, i).y > v.floor - 40)
						{
							a.m_Hook = c.m_HookState != HOOK_GRABBED || c.m_HookPos.y < pos(w, i).y - 46;
							aim(a, {0, -100});
						}
						if(pos(w, i).y >= v.top)
							return false;
					}
					if(!step(w, p, u))
						return false;

					if(broke < 0 && ready(w, g, i, v.to))
						broke = t;
					if(broke < 0 && t > 22 && vel(w, i).y > 0)
						return false;
					if(broke >= 0 && ready(w, g, i, v.to) && pos(w, i).x >= v.x + 110 && tee(w, i)->IsGrounded())
						return true;
				}
				return false;
			}
			bool climb(World &w, Path &p) const
			{
				int front = pos(w, 1).x > pos(w, 0).x;
				for(int i : {front, 1 - front})
				{
					int j = 1 - i;
					for(int t = 0; t < 160; ++t)
					{
						if(pos(w, i).y == v.base && std::abs(pos(w, i).x - v.x) < 4 && std::abs(vel(w, i).x) < .08f)
							break;
						auto u = neutral(w);
						u[i].m_Direction = steer(w, i, v.x);
						if(i == front && pos(w, j).y >= v.low)
							u[j].m_Direction = steer(w, j, v.x - 80);
						if(!step(w, p, u) || t == 159)
							return false;
					}

					auto src = copy(w);
					auto n = p.size();
					bool ok = false;
					for(int angle : {24, 23, 25, 26, 22, 20, 18, 16, 28, 0, -16, -24, 30, -30, 35, -35, 40, -40, 12, -12})
					{
						for(int hook : {12, 13, 14, 11, 10, 9, 8, 15, 16, 17})
						{
							for(int air : {13, 14, 12, 15, 16, 17, 18, 19, 11, 10, 9, 20, 8, 0})
							{
								if(!time())
									return false;
								++s.exp;
								reset(w, *src);
								p.resize(n);
								if(rise(w, p, i, hook, air, angle, verbose && s.exp == 1))
								{
									ok = true;
									break;
								}
							}
							if(ok)
								break;
						}
						if(ok)
							break;
					}
					if(!ok)
						return false;
				}
				return both(w, g, v.to);
			}
		};
	}

	namespace Summit
	{
		struct Barrier
		{
			int from = -1, ice = -1, to = -1;
			float edge = 0, lip = 0, thaw = 0, landing = 0, hole = 0;
			static Barrier find(const Map &g, int from)
			{
				if(from < 0 || g.a[from].kind != 1)
					return {};
				for(int ice : g.shortcuts(from))
				{
					const auto &a = g.a[ice];
					int w = g.f.w;
					int k = a.cells.front();
					if(a.by - a.ty < 6 || a.rx - a.lx < 6 || k % w == 0 || g.ids[k - 1] != from)
						continue;
					int r = k;
					while(r < (int)g.ids.size() && g.ids[r] == ice)
						++r;
					if(r >= int(g.ids.size()) || g.ids[r] < 0 || g.ids[r] == from)
						continue;
					int to = g.ids[r], x = r;
					while(x < int(g.ids.size()) && g.ids[x] == to && !g.f.thaw[x])
						++x;
					if(x >= int(g.ids.size()) || !g.f.thaw[x])
						continue;
					int next = -1;
					for(int dest : g.shortcuts(to))
					{
						auto &door = g.a[dest];
						if(door.ty == door.by && door.lx > x % w && (next < 0 || door.lx < g.a[next].lx))
							next = dest;
					}
					if(next < 0)
						continue;
					auto &shaft = g.a[next];
					int j = shaft.cells.front() + w;
					while(j < int(g.ids.size()) && g.ids[j] == to)
						j += w;
					if(j >= int(g.ids.size()) || !g.f.wall[j])
						continue;
					return {from, ice, to, (k % w) * 32.f, a.lx * 32.f, (x % w) * 32.f, (j / w) * 32.f - 15, (shaft.lx + shaft.rx + 1) * 16.f};
				}
				return {};
			}
		};
	}

	namespace Summit
	{
		struct Cross : Run
		{
			Barrier b;
			bool fly(World &w, Path &p, int i, int hop, int angle, int cast, int air, bool trace = false) const
			{
				int kicked = -1, release = -1, thaw = -1;
				for(int t = 0; t < 175; ++t)
				{
					auto u = neutral(w);
					auto &a = u[i];
					auto q = pos(w, i);
					if(kicked < 0 && q.x >= b.lip - hop)
						kicked = t;
					if(thaw < 0)
					{
						a.m_Direction = 1;
						if(kicked >= 0)
						{
							int k = t - kicked;
							a.m_Jump = k == 0 || k == air;
							a.m_Hook = k >= cast;
							aim(a, {100, float(-angle)});
						}
					}
					else
					{
						a.m_Direction = steer(w, i, b.hole);
						if(q.x < b.thaw + 42 && q.y > b.landing - 168 && vel(w, i).y >= 1 && !(core(w, i).m_Jumped & 3))
							a.m_Jump = 1;
					}
					if(!step(w, p, u))
						return false;
					q = pos(w, i);

					if(g.here(w, i) == b.ice)
						release = t;
					if(q.x < b.thaw && q.y > b.landing - 116)
						return false;
					if(release >= 0 && vel(w, i).x < .5 && q.x < b.thaw)
						return false;
					if(thaw < 0 && release >= 0 && ready(w, g, i, b.to))
						thaw = t;
					if(thaw >= 0 && q.x >= b.thaw + 54 && ready(w, g, i, b.to) && tee(w, i)->IsGrounded())
						return true;
				}
				return false;
			}
			bool pass(World &w, Path &p) const
			{
				const int front = pos(w, 1).x > pos(w, 0).x;
				for(int i : {front, 1 - front})
				{
					int j = 1 - i;
					for(int t = 0; t < 110; t++)
					{
						float goal = b.lip - 174;
						if(std::abs(pos(w, i).x - goal) < 4 && tee(w, i)->IsGrounded() && std::abs(vel(w, i).x) < .16f)
							break;
						auto u = neutral(w);
						u[i].m_Direction = steer(w, i, goal);
						if(i == front)
							u[j].m_Direction = steer(w, j, goal - 81);
						if(!step(w, p, u) || t == 109)
							return false;
					}
					auto root = copy(w);
					auto n = p.size();
					bool ok = false;
					for(int angle : {130, 120, 105, 100, 110, 95, 140, 160, 80, 75, 70, 170, 200, 65, 90, 150, 180, 220, 240})
					{
						for(int hop : {98, 108, 88, 48, 30, 65, 16, 83})
						{
							for(int cast : {14, 10, 8, 12, 16, 6, 4, 18, 20, 0})
							{
								for(int air : {8, 0, 12, 15, 18, 20})
								{
									if(!time())
										return false;
									reset(w, *root);
									p.resize(n);
									++s.exp;
									if(fly(w, p, i, hop, angle, cast, air, verbose && s.exp == 1))
									{
										ok = true;
										break;
									}
								}
								if(ok)
									break;
							}
							if(ok)
								break;
						}
						if(ok)
							break;
					}
					if(!ok)
						return false;
				}
				return both(w, g, b.to);
			}
		};
	}

	namespace Summit
	{
		struct Ladder
		{
			int from = -1, to = -1;
			float x = 0, base = 0, lip = 0, right = 0, roof = 0;
			static Ladder find(const Map &g, int from)
			{
				if(from < 0 || g.a[from].kind != 1)
					return {};
				const auto &f = g.f;
				for(int ice : g.shortcuts(from))
				{
					auto &a = g.a[ice];
					if(a.ty != a.by || a.rx - a.lx != 2 || a.lx == 0 || a.rx + 3 >= f.w)
						continue;
					int c = a.lx + 1, t = a.ty, b = a.ty + 1;
					if(b >= f.h || g.ids[b * f.w + c] != from)
						continue;
					while(b < f.h && g.ids[b * f.w + c] == from)
						++b;
					if(b >= f.h || !f.wall[b * f.w + c])
						continue;
					while(t >= 2 && f.thaw[(t - 1) * f.w + c] && f.ice[(t - 2) * f.w + c])
						t -= 2;
					if(t < 2 || a.ty - t < 4 || !f.wall[t * f.w + c + 2] || !f.wall[t * f.w + c + 3])
						continue;
					int k = (t - 1) * f.w + c;
					if(g.ids[k] < 0 || g.a[g.ids[k]].kind != 1 || g.ids[k + 2] != g.ids[k])
						continue;
					return {from, g.ids[k], 32.f * c + 16, 32.f * b - 15, 32.f * t - 15, 32.f * (c + 2), 32.f * (a.ty + 1)};
				}
				return {};
			}
		};
		struct Stairs : Run
		{
			Ladder z;
			bool ascend(World &w, Path &p, int i, int slope, int hook, int air, int side, bool debug = false) const
			{
				for(int t = 0; t < 122; ++t)
				{
					auto u = neutral(w);
					auto &a = u[i];
					auto &c = core(w, i);
					auto q = pos(w, i);
					if(Route::available(w, i))
					{
						a.m_Jump = t == 0 || t == air;
						if(t >= hook)
						{
							a.m_Hook = c.m_HookState == HOOK_IDLE || c.m_HookState == HOOK_FLYING ||
								   (c.m_HookState == HOOK_GRABBED && c.m_HookPos.y < q.y - 46);
							aim(a, {float(slope), -100});
						}
						if(q.y < z.roof + side)
							a.m_Direction = 1;
					}
					if(!step(w, p, u))
						return false;
					q = pos(w, i);

					if(t > 25 && vel(w, i).y > 1 && q.y > z.lip)
						return false;
					if(q.x > z.right - 10 && q.y == z.lip && tee(w, i)->IsGrounded() && g.here(w, i) == z.to)
						return true;
				}
				return false;
			}
			bool climb(World &w, Path &p) const
			{
				int front = pos(w, 1).x > pos(w, 0).x;
				for(int i : {front, 1 - front})
				{
					int j = 1 - i;
					for(int t = 0; t < 145; t++)
					{
						if(pos(w, i).y == z.base && std::abs(pos(w, i).x - z.x) < 4 && std::abs(vel(w, i).x) < .08f)
							break;
						auto u = neutral(w);
						u[i].m_Direction = steer(w, i, z.x);
						if(i == front)
							u[j].m_Direction = steer(w, j, z.x - 120);
						if(!step(w, p, u) || t == 144)
							return false;
					}
					auto root = copy(w);
					auto n = p.size();
					bool ok = false;
					for(int slope : {12, 15, 18, 10, 20, 23, 25, -15, 0, 7, -10, 30, -20, 40})
					{
						for(int hook : {4, 22, 8, 12, 16, 0, 18, 20, 24, 26, 28, 30, 14, 6, 10})
						{
							for(int air : {18, 16, 14, 20, 22, 24, 26, 28, 30, 32, 12, 10, 8, 0})
							{
								for(int side : {-130, -70, -40, 0, 50})
								{
									if(!time())
										return false;
									++s.exp;
									p.resize(n);
									reset(w, *root);
									if(ascend(w, p, i, slope, hook, air, side, verbose && s.exp == 1))
									{
										ok = true;
										break;
									}
								}
								if(ok)
									break;
							}
							if(ok)
								break;
						}
						if(ok)
							break;
					}
					if(!ok)
						return false;
				}
				// The first tee coasts onto the shelf while the second ascends.
				for(int t = 0; t < 163 && !both(w, g, z.to); ++t)
				{
					if(!step(w, p, neutral(w)) || g.here(w, 0) != z.to || g.here(w, 1) != z.to)
						return false;
				}
				return both(w, g, z.to);
			}
		};
	}

	namespace Summit
	{

		struct Section
		{
			Hole first, second;
			Bend turn;
			Vent vent;
			Barrier wall;
			Ladder stairs;

			bool find(const Map &g, int entry)
			{
				if(entry < 0 || entry >= int(g.a.size()))
					return false;
				first = Hole::find(g, entry);
				second = Hole::find(g, first.to);
				turn = Bend::find(g, second.to);
				vent = Vent::find(g, turn.to);
				wall = Barrier::find(g, vent.to);
				stairs = Ladder::find(g, wall.to);
				return stairs.to >= 0 && turn.edge - turn.left == 160 && turn.base - turn.top == 49 &&
				       turn.end - turn.top == 465 && stairs.x == wall.hole;
			}
		};

		// deadline is measured in seconds since st.start. The caller owns the world
		// and may append the returned raw pairs directly to its existing journal.
		inline Path solve(World &world, const Map &g, Stat &st, double deadline, bool verbose = false)
		{
			Run run{g, st, deadline, verbose};
			if(!run.time() || !world.Collision() || !tee(world, 0) || !tee(world, 1))
				return {};
			int from = g.here(world, 0);
			Section s;
			if(from < 0 || !both(world, g, from) || !s.find(g, from))
				return {};
			auto w = copy(world);
			Path p;
			p.reserve(2400);
			auto stage = [&](const char *what, bool ok) {
				return ok;
			};
			if(!stage("first", Thread{run, s.first}.climb(*w, p)))
				return {};
			if(!stage("second", Thread{run, s.second}.climb(*w, p, true)))
				return {};
			Descent corner{{run, s.turn}};
			if(!stage("approach", corner.approach(*w, p, s.second.x)))
				return {};
			if(!stage("bend", corner.down(*w, p)))
				return {};
			if(!stage("rise", Up{run, s.vent}.climb(*w, p)))
				return {};
			if(!stage("cross", Cross{run, s.wall}.pass(*w, p)))
				return {};
			if(!stage("stairs", Stairs{run, s.stairs}.climb(*w, p)))
				return {};
			auto replay = copy(world);
			for(const auto &u : p)
			{
				if(!run.time())
					return {};
				applyTick(*replay, u);
				++st.sim;
				for(int i : {0, 1})
				{
					if(replay->invalid || g.here(*replay, i) < 0 || g.f.tele[g.f.at(pos(*replay, i))])
						return {};
				}
			}
			if(!stage("replay", Route::same(*w, *replay) && both(*replay, g, s.stairs.to)) || !run.time())
				return {};
			return p;
		}
	}

	namespace Veil
	{
		using namespace Duo;
		using Rooms::Map;
		using Route::Stat;

		// Two vertical ice sheets separated by a chamber with an offset drop.
		struct Gap
		{
			int from = -1, ice = -1, to = -1, d = 0;
			float in = 0, out = 0, top = 0, floor = 0, lip = 0, exitFloor = 0, back = 0;
			float before(float x) const { return (in - x) * d; }
			float past(float x) const { return (x - out) * d; }
		};
		struct Layout
		{
			Gap a, b;
			float shaft = 0;
			static std::vector<Gap> gaps(const Map &g, int room)
			{
				std::vector<Gap> result;
				if(room < 0 || room >= (int)g.a.size() || g.a[room].kind != 1)
					return result;
				const auto &f = g.f;
				for(auto &[ice, entry] : g.a[room].neighbors)
				{
					auto &r = g.a[ice];
					if(r.kind != 2 || r.by - r.ty < r.rx - r.lx || r.rx - r.lx < 1)
						continue;
					for(auto &[to, exit] : r.neighbors)
					{
						if(to == room || g.a[to].kind != 1)
							continue;
						for(int d : {1, -1})
						{
							int low = -1, high = f.h, far = -1;
							for(auto e : entry)
								if(e.to - e.from == d)
								{
									low = std::max(low, e.from / f.w);
									high = std::min(high, e.from / f.w);
								}
							for(auto e : exit)
								if(e.to - e.from == d)
									far = std::max(far, e.from / f.w);
							if(low < 0 || far < 0)
								continue;
							int x = d > 0 ? r.lx : r.rx, edge = x - d;
							while(f.inside(edge - d, low) && g.ids[low * f.w + edge - d] == room)
								edge -= d;
							Gap h{room, ice, to, d};
							h.in = (d > 0 ? r.lx : r.rx + 1) * 32.f;
							h.out = (d > 0 ? r.rx + 1 : r.lx) * 32.f;
							h.top = high * 32.f;
							h.floor = (low + 1) * 32.f - 15;
							h.lip = (r.ty) * 32.f;
							h.exitFloor = (far + 1) * 32.f - 15;
							h.back = (edge + (d < 0)) * 32.f + d * 15;
							result.push_back(h);
						}
					}
				}
				return result;
			}
			static Layout find(const Map &g, int room)
			{
				for(auto a : gaps(g, room))
					for(auto b : gaps(g, a.to))
					{
						if(a.d != 1 || b.d != -1 || a.from == b.to || b.floor - b.exitFloor < 64 || b.floor < a.exitFloor + 64)
							continue;
						int k = int(a.exitFloor + 16) / 32 * g.f.w + int(a.out) / 32;
						while(k < (int)g.ids.size() && g.f.wall[k])
							++k;
						if(k < (int)g.ids.size() && g.ids[k] == a.to)
							return {a, b, (k % g.f.w) * 32.f};
					}
				return {};
			}
		};

		struct Run
		{
			const Map &g;
			Stat &s;
			double stop;
			bool verbose;
			Layout geo;
			bool time() const { return s.sec() < stop; }
			bool step(World &w, Path &p, const Pair &u)
			{
				if(!time())
					return false;
				applyTick(w, u);
				++s.sim;
				p.push_back(u);
				for(int i : {0, 1})
				{
					if(!tee(w, i) || !std::isfinite(pos(w, i).x) || !std::isfinite(pos(w, i).y) || g.here(w, i) < 0)
						return false;
					s.frozen += !Route::available(w, i);
					s.catchCount += core(w, i).HookedPlayer() == w.cid(1 - i);
				}
				return true;
			}
			bool ready(World &w, int i, int room) const { return g.here(w, i) == room && Route::free(w, i, g.f); }
			bool both(World &w, int room) const { return ready(w, 0, room) && ready(w, 1, room); }
			bool ground(World &w, int i) const { return tee(w, i)->IsGrounded() && std::abs(vel(w, i).y) < .01f; }
			void info(const char *label, World &w, Path &p) {}
			bool wait(World &w, Path &p, int room)
			{
				for(int n = 0; n < 220 && time(); n++)
				{
					if(both(w, room) && ground(w, 0) && ground(w, 1))
						return true;
					if(!step(w, p, neutral(w)))
						return false;
				}
				return false;
			}
			// Simulate one arc. The launch and release conditions use distances to
			// the entrance and the ceiling, so they are evaluated on the live motion.
			bool arc(World &w, Path &p, int i, const Gap &h, vec2 anchor, float fire, float jump, float release, float air, bool log = false, int help = -999, int hold = 0, int lead = 0)
			{
				bool shot = false, jumped = false, extra = false, ice = false;
				int pulling = 0;
				for(int t = 0; t < 145 && time(); ++t)
				{
					auto x = pos(w, i);
					float left = h.before(x.x);

					if(g.here(w, i) == h.to && ice && h.past(x.x) > 16)
						return true;
					if(ice && ground(w, i) && std::abs(vel(w, i).x) < .5f)
						return false;
					if(x.y > h.floor + 32 && !ice)
						return false;
					auto u = neutral(w);
					auto &v = u[i];
					if(left <= help && pulling < hold)
					{
						auto &other = u[1 - i];
						other.m_Hook = 1;
						aim(other, x + vel(w, i) * float(lead) - pos(w, 1 - i));
						++pulling;
					}
					if(!ice)
					{
						v.m_Direction = h.d;
						if(!shot && left <= fire)
							shot = true;
						if(shot && left > release)
						{
							v.m_Hook = 1;
							aim(v, anchor - x);
						}
						if(!jumped && left <= jump)
						{
							v.m_Jump = 1;
							jumped = true;
						}
						else if(!extra && left <= air && !(core(w, i).m_Jumped & 1))
						{
							v.m_Jump = 1;
							extra = true;
						}
					}
					if(!step(w, p, u))
						return false;
					ice |= g.here(w, i) == h.ice;
				}
				return false;
			}
			bool tunnel(World &w, Path &p, int i, float y, float left, float right)
			{
				// Brief hook pulses steer the runner along the thaw strip. Resolve
				// every pulse natively and keep only a clear, moving exit.
				auto tmp = copy(w);
				Path edge;
				for(int pulse : {4, 2, 3, 5, 6, 7, 9})
					for(int angle : {0, 85, 120, 50, 140, 160, 190, 210, 260, 70})
						for(int trigger : {16, 18, 22, 24, 20, 27})
							for(int start : {18, 8, 28, 38, 52})
							{
								if(!time())
									return false;
								++s.exp;
								reset(*tmp, w);
								edge.clear();
								int duration = 0;
								for(int n = 0; n < 220; n++)
								{
									auto x = pos(*tmp, i);
									auto v = neutral(*tmp);
									auto &u = v[i];
									u.m_Direction = -1;
									if(x.x < left - 20 && ready(*tmp, i, geo.a.from))
									{
										reset(w, *tmp);
										p.insert(p.end(), edge.begin(), edge.end());
										info("tunnel", w, p);
										return true;
									}
									if(x.x <= right + start)
									{
										u.m_Jump = ground(*tmp, i) || (!(core(*tmp, i).m_Jumped & 3) && vel(*tmp, i).y > 2);
										if(duration == 0 && x.y > y + trigger && core(*tmp, i).m_HookState == HOOK_IDLE)
											duration = pulse;
										if(duration > 0)
										{
											--duration;
											u.m_Hook = 1;
											aim(u, vec2(-float(angle), -100));
										}
									}
									if(!step(*tmp, edge, v) || (!Route::available(*tmp, i) && vel(*tmp, i).y >= 0))
										break;
								}
							}
				return false;
			}
			bool upper(World &w, Path &p)
			{
				auto &a = geo.a;
				if(std::max(pos(w, 0).x, pos(w, 1).x) <= a.in - 64)
					return true;
				for(auto &[id, edges] : g.a[a.from].neighbors)
				{
					const auto &strip = g.a[id];
					if(strip.kind != 2 || strip.ty < 2 || strip.ty != strip.by || strip.rx - strip.lx < 6 || !g.f.thaw[strip.cells.front() - g.f.w])
						continue;
					float y = strip.ty * 32.f - 32, left = strip.lx * 32.f, right = (strip.rx + 1) * 32.f;
					float ledge = right;
					int high = (strip.ty - 2) * g.f.w + strip.rx;
					while(high % g.f.w + 1 < g.f.w && g.f.wall[high])
					{
						++high;
						ledge = (high % g.f.w) * 32.f;
					}
					for(int t = 0; t < 260; t++)
					{
						auto u = neutral(w);
						int done = 0;
						for(int i : {0, 1})
						{
							auto x = pos(w, i);
							if(x.x < left - 16 || (x.y >= y + 47 && ground(w, i) && ready(w, i, a.from)))
							{
								++done;
								continue;
							}
							if(x.y < y - 128)
							{
								u[i].m_Direction = 1;
								if(x.x < ledge - 32)
								{
									u[i].m_Hook = 1;
									aim(u[i], vec2(300, -13));
								}
								if(ground(w, i) && vel(w, i).x >= 8 && x.x < ledge - 92)
									u[i].m_Jump = 1;
							}
							else if(x.y < y + 40)
							{
								u[i].m_Direction = -1;
							}
						}
						if(done == 2)
							break;
						if(!step(w, p, u))
							return false;
					}
					info("tunnel entry", w, p);
					int first = pos(w, 1).x < pos(w, 0).x;
					for(int i : {first, 1 - first})
						if(pos(w, i).x > left - 16 && !tunnel(w, p, i, y, left, right))
							return false;
					return true;
				}
				return false;
			}
			// Move the pair to the left edge of the lower chamber, then give the
			// front player clear space to build horizontal speed towards the sheet.
			bool stage(World &w, Path &p)
			{
				const auto &a = geo.a;
				if(!upper(w, p))
					return false;
				for(int t = 0; t < 290 && time(); t++)
				{
					auto v = neutral(w);
					int done = 0;
					for(int i : {0, 1})
					{
						auto x = pos(w, i);
						int right = pos(w, 1).x > pos(w, 0).x;
						float goal = a.back + (i == right ? 73 : 0);
						float error = goal - x.x - vel(w, i).x * (ground(w, i) ? 1.f : 2.f);
						v[i].m_Direction = (error > 4) - (error < -4);
						if(ground(w, i) && std::abs(x.y - a.floor) < 2 && x.x < a.back + 105)
							done++;
					}
					if(done == 2)
						return both(w, a.from);
					if(!step(w, p, v))
						return false;
				}
				return false;
			}
			bool first(World &w, Path &p, int i)
			{
				auto tmp = copy(w);
				Path edge;
				auto &a = geo.a;
				for(int fire : {110, 120, 100, 130, 90, 140, 160, 190, 240})
					for(int jump : {16, 30, 7, 46, 70, 105, 165})
						for(int ax : {-64, -32, 0, 96, 160})
						{
							if(!time())
								return false;
							reset(*tmp, w);
							edge.clear();
							++s.exp;
							if(!arc(*tmp, edge, i, a, {a.in + ax, a.floor - 80}, fire, jump, -1, -1))
								continue;
							if(!ready(*tmp, 1 - i, a.from) && g.here(*tmp, 1 - i) != a.to)
								continue;
							reset(w, *tmp);
							p.insert(p.end(), edge.begin(), edge.end());
							info("first", w, p);
							return true;
						}
				return false;
			}
			bool descend(World &w, Path &p, int i, bool shelf)
			{
				auto &a = geo.a;
				auto &b = geo.b;
				for(int t = 0; t < 170 && time(); ++t)
				{
					auto x = pos(w, i);
					auto v = neutral(w);
					if(x.y < a.exitFloor + 20)
						v[i].m_Direction = 1;
					else if(!shelf)
					{
						if(ground(w, i) && std::abs(x.y - b.floor) < 2 && x.x >= b.back - 2 && std::abs(vel(w, i).x) < .5f)
							return true;
						v[i].m_Direction = 1;
					}
					else
					{
						if(x.y > b.floor - 125)
							return false;
						if(ground(w, i) && std::abs(x.y - b.floor + 160) < 2 && x.x <= b.in + 48 && std::abs(vel(w, i).x) < .5f)
							return true;
						v[i].m_Direction = -1;
						if(x.y > b.floor - 245 && x.x > b.in + 100 && !(core(w, i).m_Jumped & 3))
							v[i].m_Jump = 1;
						if(x.y > b.floor - 395 && x.x > b.in + 100)
						{
							v[i].m_Hook = 1;
							aim(v[i], vec2(b.in + 72, b.floor - 302) - x);
						}
					}
					if(!step(w, p, v) || !ready(w, i, b.from))
						return false;
				}
				return false;
			}

			bool second(World &w, Path &p, int i, bool far)
			{
				auto tmp = copy(w);
				Path edge;
				auto &b = geo.b;
				for(int fire : {330, 370, 310, 280, 260, 230, 190})
					for(int jump : {14, 18, 10, 24, 6})
						for(int help : {12, 24, 0, -10, -20, -30, -40})
							for(int hold : {3, 6, 4, 2, 8})
								for(int lead : {2, 1, 3})
								{
									if(!time())
										return false;
									reset(*tmp, w);
									edge.clear();
									++s.exp;
									if(!arc(*tmp, edge, i, b, {b.in + 96, b.floor - 112}, fire, jump, 125, -1, false, help, hold, lead))
										continue;
									if(!ready(*tmp, 1 - i, far ? b.to : b.from))
										continue;
									for(int t = 0; t < 169 && !ready(*tmp, i, b.to); t++)
										if(!step(*tmp, edge, neutral(*tmp)))
											return false;
									if(!ready(*tmp, i, b.to) || !ready(*tmp, 1 - i, far ? b.to : b.from))
										continue;
									reset(w, *tmp);
									p.insert(p.end(), edge.begin(), edge.end());
									info("second", w, p);
									return true;
								}
				return false;
			}
			bool pair(World &w, Path &p)
			{
				if(!stage(w, p))
				{
					info("stage failed", w, p);
					return false;
				}
				info("stage", w, p);
				int front = pos(w, 1).x > pos(w, 0).x;
				if(!first(w, p, front))
				{
					info("first failed", w, p);
					return false;
				}
				for(int t = 0; t < 185 && pos(w, front).x < geo.a.out + 110; ++t)
				{
					auto v = neutral(w);
					v[front].m_Direction = 1;
					if(!step(w, p, v))
						return false;
				}
				if(!first(w, p, 1 - front) || !wait(w, p, geo.a.to))
				{
					info("first failed", w, p);
					return false;
				}
				info("chamber", w, p);
				front = pos(w, 1).x > pos(w, 0).x;
				if(!descend(w, p, front, false) || !descend(w, p, 1 - front, true))
				{
					info("descend failed", w, p);
					return false;
				}
				info("staged second", w, p);
				if(!second(w, p, front, false))
				{
					info("second failed", w, p);
					return false;
				}
				for(int t = 0; t < 110; t++)
				{
					auto x = pos(w, 1 - front);
					if(x.x > geo.b.back - 2 && ground(w, 1 - front) && std::abs(vel(w, 1 - front).x) < .5f)
						break;
					auto v = neutral(w);
					v[1 - front].m_Direction = 1;
					if(!step(w, p, v))
						return false;
				}
				info("return hook", w, p);
				return second(w, p, 1 - front, true) && both(w, geo.b.to);
			}
		};
		inline Path plan(World &origin, const Map &g, Stat &st, double deadline, bool verbose = false)
		{
			if(st.sec() >= deadline || !tee(origin, 0) || !tee(origin, 1))
				return {};
			auto geo = Layout::find(g, g.here(origin, 0));
			Run r{g, st, deadline, verbose, geo};
			if(geo.a.from < 0 || !r.both(origin, geo.a.from))
				return {};
			auto w = copy(origin);
			Path p;
			if(!r.pair(*w, p) || !r.time())
				return {};
			auto replay = copy(origin);
			for(auto &u : p)
			{
				if(!r.time())
					return {};
				applyTick(*replay, u);
				++st.sim;
			}
			if(!r.both(*replay, geo.b.to))
				return {};
			for(int i : {0, 1})
				if(pos(*replay, i) != pos(*w, i) || vel(*replay, i) != vel(*w, i))
					return {};
			return p;
		}
	}

	namespace Pier
	{
		using namespace Route;
		using Rooms::Map;

		// Identify a one-tile tube bracketed by two single freeze cells, with a
		// vertical shared shaft on its upstream side. Direction is finish-oriented.
		struct Shape
		{
			int lower = -1, lip = -1, upper = -1, tube = -1, out = -1, dir = 0;
			int gate[2] = {-1, -1};
			float base = 0, x = 0, side = 0, top = 0, shelf = 0;
			bool detect(const Map &g, int id)
			{
				const auto &f = g.f;
				auto area = [&](int k) { return k >= 0 && k < (int)g.ids.size() ? g.ids[k] : -1; };
				for(auto &r : g.a)
				{
					if(r.kind != 1 || r.ty != r.by || r.rx - r.lx < 3 || r.neighbors.size() != 2 || r.lx < 2 || r.rx + 2 >= f.w)
						continue;
					for(int d : {1, -1})
					{
						int p = r.ty * f.w + (d > 0 ? r.lx : r.rx) - d, q = r.ty * f.w + (d > 0 ? r.rx : r.lx) + d;
						int u = area(p - d), v = area(q + d), m = area(p + d);
						if(!f.ice[p] || !f.ice[q] || area(p) < 0 || area(q) < 0 || g.a[area(p)].cells.size() != 1 || g.a[area(q)].cells.size() != 1 ||
							u < 0 || v < 0 || g.a[u].kind != 1 || g.a[v].kind != 1 || f.dist[p] <= f.dist[q])
							continue;
						for(auto &[a, links] : g.a[u].neighbors)
						{
							auto &ice = g.a[a];
							if(ice.kind != 2 || ice.ty != ice.by || ice.rx - ice.lx < 2 || ice.ty <= r.by || ice.by + 1 >= f.h)
								continue;
							int center = (ice.rx + ice.lx) / 2 + ice.ty * f.w, b = area(center + f.w);
							if(b < 0 || g.a[b].kind != 1 || area(center - f.w) != u || (id != m && id != u && id != b))
								continue;
							int k = center + f.w;
							while(area(k + f.w) == b)
								k += f.w;
							if(k + f.w >= f.w * f.h || !f.wall[k + f.w])
								continue;
							lower = b;
							upper = u;
							lip = a;
							tube = m;
							out = v;
							dir = d;
							gate[0] = p;
							gate[1] = q;
							base = f.center(k).y + 1;
							x = f.center(k).x;
							side = (d > 0 ? ice.rx + 1 : ice.lx) * 32.f;
							top = ice.ty * 32.f;
							shelf = (r.ty + 1) * 32.f - 15;
							return true;
						}
					}
				}
				return false;
			}
		};

		struct Planner
		{
			const Map &g;
			Stat &s;
			double deadline;
			bool verbose;
			Shape h;
			Path path;
			bool open() const { return s.sec() < deadline; }
			bool freePair(World &w, int area) const
			{
				for(int i : {0, 1})
					if(g.here(w, i) != area || !free(w, i, g.f))
						return false;
				return true;
			}
			void step(World &w, Pair p, Path &seq)
			{
				applyTick(w, p);
				seq.push_back(p);
				++s.sim;
			}
			void append(World &w, const Path &seq)
			{
				play(w, seq);
				s.sim += seq.size();
				path.insert(path.end(), seq.begin(), seq.end());
			}
			void log(World &w, const char *phase) {}
			static void hit(World &w, int i, Input &a)
			{
				switchTo(w, i, WEAPON_HAMMER, a);
				aim(a, pos(w, 1 - i) - pos(w, i));
				a.m_Fire = cycle(a.m_Fire, true);
			}
			// Search the ice-free component in overlapping windows. If a greedy
			// endpoint has no continuation, spin the next window up before that bend.
			bool traverse(World &w, Team::Search &solver)
			{
				const auto &field = solver.f;
				float old = high(field, w);
				if(old <= 95)
					return true;
				for(int mode : {0, 1, 2})
				{
					if(s.sec() >= solver.stop)
						return false;
					solver.mode = mode;
					auto a = solver.find(w, std::min(500.f, old - 75), mode == 0 ? 175 : 230);
					if(a.d > old - 90 && a.d > 95)
						continue;
					for(float keep : {1.f, .60f, .35f})
					{
						World z;
						reset(z, w);
						int n = int(a.path.size() * keep);
						play(z, a.path, 0, n);
						s.sim += n;
						if(!freePair(z, h.lower) || (high(field, z) > old - 85 && high(field, z) > 95))
							continue;
						int offset = (int)path.size();
						path.insert(path.end(), a.path.begin(), a.path.begin() + n);
						if(traverse(z, solver))
						{
							reset(w, z);
							return true;
						}
						path.resize(offset);
					}
				}
				return false;
			}
			bool approach(World &w)
			{
				int goal = g.f.at({h.x, h.base});
				auto field = g.retarget({goal}, h.lower);
				Team::Search solver{field, s, deadline, false};
				if(!traverse(w, solver))
					return false;
				// Separate stacked arrivals. Give the outside tee enough lateral
				// room to jump without consuming the inside tee's ground jump.
				int inside = h.dir * pos(w, 0).x > h.dir * pos(w, 1).x ? 0 : 1;
				for(int t = 0; t < 95 && open(); ++t)
				{
					Pair a = neutral(w);
					bool ready = true;
					for(int i : {0, 1})
					{
						float dx = h.dir * (h.side - pos(w, i).x), v = h.dir * vel(w, i).x;
						switchTo(w, i, WEAPON_HAMMER, a[i]);
						a[i].m_Direction = h.dir * (i == inside ? 1 : Team::sign(dx - 57 - v, 3));
						ready &= tee(w, i)->IsGrounded() && std::abs(pos(w, i).y - h.base) < 2 && std::abs(v) < 1 &&
							 (i == inside ? dx <= 16 : dx >= 51 && dx <= 63);
					}
					if(ready && t >= 4)
						return true;
					step(w, a, path);
				}
				return false;
			}
			bool lift(World &w)
			{
				log(w, "lift");
				int d = h.dir;
				// Sample both launch orders, the separation of the jumps and the
				// height at which each tee starts pulling on the shaft wall.
				World z;
				Path seq;
				for(int lead : {0, 1})
					for(int start : {155, 180, 130, 210, 95, 65, 245})
						for(int delay = 3; delay <= 25; delay += 2)
							for(int rise : {180, 130, 95, 230})
							{
								if(!open())
									return false;
								reset(z, w);
								seq.clear();
								++s.exp;
								int other = 1 - lead;
								for(int t = 0; t < 96; t++)
								{
									Pair a = neutral(z);
									for(int i : {0, 1})
									{
										vec2 p = pos(z, i);
										int elapsed = t - (i == lead ? 0 : delay);
										auto &c = core(z, i);
										auto &v = a[i];
										v.m_Direction = d;
										if(elapsed < 0)
											continue;
										if(elapsed == 0)
											v.m_Jump = 1;
										float climbed = h.base - p.y, thresh = i == lead ? start : rise;
										if(climbed > thresh && p.y > h.top + 35)
										{
											v.m_Hook = 1;
											aim(v, {h.side - p.x, -220});
										}
										if(climbed > thresh && vel(z, i).y > -4 && p.y > h.top + 115 && !(c.m_Jumped & 2))
											v.m_Jump = 1;
									}
									if(!available(z, lead) && !available(z, other))
										break;
									// The tile phase still tests the previous swept segment.
									// Hitting on the first air sample would immediately refreeze.
									if(pos(z, lead).y < h.top && tee(z, lead)->m_PrevPos.y < h.top && !available(z, lead) && available(z, other) && distance(pos(z, other), pos(z, lead)) < 62)
									{
										hit(z, other, a[other]);
										a[other].m_Hook = 0;
									}
									step(z, a, seq);
									if(available(z, lead) && pos(z, lead).y < h.top)
									{
										if(finishLift(z, seq, lead))
										{
											append(w, seq);
											log(w, "upper");
											return true;
										}
										break;
									}
									if(t > 55 && pos(z, lead).y > h.top + 110 && vel(z, lead).y > 0)
										break;
								}
							}
				return false;
			}
			bool finishLift(World &z, Path &seq, int lead)
			{
				int other = 1 - lead;
				bool pulling = false;
				for(int t = 0; t < 82; t++)
				{
					auto p = pos(z, lead), q = pos(z, other);
					Pair a = neutral(z);
					auto &v = a[lead];
					v.m_Direction = h.dir;
					if(freePair(z, h.upper))
						return p.y <= h.shelf && q.y <= h.shelf;
					if(!available(z, lead) || q.y > h.top + 75)
						return false;
					if(p.y < h.top - 142 || vel(z, lead).y > -3)
						pulling = true;
					if(!pulling)
					{
						v.m_Hook = 1;
						aim(v, {h.side - p.x, -205});
					}
					else
					{
						if(core(z, lead).HookedPlayer() == z.cid(other) || core(z, lead).m_HookState == HOOK_IDLE || core(z, lead).m_HookState == HOOK_FLYING)
						{
							v.m_Hook = 1;
							aim(v, q - p);
						}
						if(!(core(z, lead).m_Jumped & 2) && vel(z, lead).y > -6)
							v.m_Jump = 1;
						if(q.y < h.top - 45 && distance(p, q) < 60 && !available(z, other))
							hit(z, lead, v);
					}
					step(z, a, seq);
				}
				return false;
			}
			// Push the front tee past the tile, thaw it, pull the rear tee through
			// with a hook, then turn around for the second thaw. The shelf may end
			// before this can happen, so include recoveries using an air jump.
			bool tube(World &w, int gate)
			{
				int d = h.dir, target = gate ? h.out : h.tube;
				float edge = g.f.center(h.gate[gate]).x * d - 16;
				auto x = [&](World &z, int i) { return d * pos(z, i).x - edge; };
				World z;
				Path seq;
				for(int turn : {143, 168, 190, 120, 106, 220, 245})
					for(int leap = 0; leap <= (gate ? 2 : 0); ++leap)
						for(int brake : {0, 2, 4, 6, 8, 10, 12, 16, 20, 24, 28, 32, 36, 40})
						{
							if(!open())
								return false;
							++s.exp;
							reset(z, w);
							seq.clear();
							int lead = x(z, 0) > x(z, 1) ? 0 : 1, other = 1 - lead;
							int phase = 0;
							bool jumped = false;
							for(int t = 0; t < 230; ++t)
							{
								Pair a = neutral(z);
								for(int i : {0, 1})
									switchTo(z, i, WEAPON_HAMMER, a[i]);
								if(!phase && x(z, other) > x(z, lead))
									std::swap(lead, other);
								auto &l = a[lead], &b = a[other];
								float xa = x(z, lead), xb = x(z, other);
								float sep = distance(pos(z, lead), pos(z, other));
								if(freePair(z, target))
								{
									append(w, seq);
									log(w, "tube");
									return true;
								}
								if(xa >= 32 && available(z, lead) && !phase)
									phase = 1;
								if(phase == 0)
								{
									l.m_Direction = d;
									b.m_Direction = d;
									if(xb >= -brake && xb < 0 && vel(z, other).x * d > 2)
										b.m_Direction = 0;
									if(xa >= 32 && tee(z, lead)->m_PrevPos.x * d >= edge + 32 && sep < 62 && !tee(z, other)->GetReloadTimer())
										hit(z, other, b);
									if(!available(z, other) && !available(z, lead))
										break;
								}
								else
								{
									if(available(z, other))
										b.m_Direction = d;
									if(xb >= 32 && tee(z, other)->m_PrevPos.x * d >= edge + 32 && sep < 62 && !available(z, other) && !tee(z, lead)->GetReloadTimer())
									{
										hit(z, lead, l);
										l.m_Direction = d;
									}
									else
									{
										if(core(z, lead).m_HookState >= HOOK_FLYING || core(z, lead).m_HookState == HOOK_IDLE)
										{
											l.m_Hook = 1;
											aim(l, pos(z, other) - pos(z, lead));
										}
										if(xb > 40 || xa > turn)
											phase = 2;
										if(gate && leap && !jumped && ((leap == 1 && pos(z, lead).y - h.shelf > 50) || (leap == 2 && pos(z, lead).y - h.shelf > 96)))
										{
											l.m_Jump = 1;
											jumped = true;
										}
										l.m_Direction = phase == 2 ? -d : d;
										if(gate && phase == 2 && pos(z, lead).y > h.shelf + 45)
										{
											float dx = xb - xa - vel(z, lead).x * d * 4;
											l.m_Direction = Team::sign(dx, 2) * d;
										}
									}
								}
								step(z, a, seq);
								if(gate && (!available(z, lead) && !available(z, other)))
									break;
							}
						}
				return false;
			}
			bool solve(World &w)
			{
				if(!open() || g.here(w, 0) != g.here(w, 1) || !h.detect(g, g.here(w, 0)))
					return false;
				if(g.here(w, 0) == h.lower)
				{
					for(int j = 0; j < 200 && open() && (!available(w, 0) || !available(w, 1)); ++j)
						step(w, neutral(w), path);
					if(!freePair(w, h.lower) || !approach(w) || !lift(w))
						return false;
				}
				if(g.here(w, 0) == h.upper && !tube(w, 0))
					return false;
				return g.here(w, 0) == h.tube && tube(w, 1) && freePair(w, h.out);
			}
		};
		inline Path plan(World &root, const Map &g, Stat &s, double deadline, bool verbose = false)
		{
			Planner p{g, s, deadline, verbose};
			if(!p.open())
				return {};
			auto w = copy(root);
			if(!p.solve(*w))
			{
				p.log(*w, "stop");
				return {};
			}
			auto verify = copy(root);
			play(*verify, p.path);
			s.sim += p.path.size();
			if(!same(*verify, *w) || !p.freePair(*verify, p.h.out))
				return {};
			return std::move(p.path);
		}
	}

	namespace Delta
	{
		using namespace Duo;
		using Drops::Run;
		using Rooms::Map;
		using Route::Stat;

		// A wide frozen floor, interrupted by a shorter aperture in its solid backing.
		struct Floor
		{
			int src = -1, ice = -1, dst = -1;
			float top = 0, lo = 0, hi = 0, thaw = 0, level = 0;
			int dir = 0;
			float mid() const { return (lo + hi) * .5f; }
			static Floor detect(const Map &m, int src)
			{
				Floor out;
				if(src < 0 || m.a[src].kind != 1)
					return out;
				const auto &f = m.f;
				for(int ice : m.shortcuts(src))
				{
					auto &a = m.a[ice];
					if(a.ty != a.by)
						continue;
					for(auto &[dst, links] : a.neighbors)
					{
						if(dst == src || m.a[dst].kind != 1)
							continue;
						float lo = Route::INF, hi = -Route::INF;
						for(auto e : links)
							if(e.to - e.from == f.w)
							{
								lo = std::min(lo, f.center(e.to).x - 16);
								hi = std::max(hi, f.center(e.to).x + 16);
							}
						if(hi - lo < 32 || hi - lo >= a.cells.size() * 32.f)
							continue;
						float tx = 0, ty = Route::INF;
						int n = 0;
						for(int k : m.a[dst].cells)
							if(f.thaw[k])
							{
								auto p = f.center(k);
								if(p.y < ty)
								{
									ty = p.y;
									tx = 0;
									n = 0;
								}
								if(p.y == ty)
								{
									tx += p.x;
									++n;
								}
							}
						if(!n)
							continue;
						tx /= n;
						return {src, ice, dst, a.ty * 32.f, lo, hi, tx, ty, Team::sign(tx - (lo + hi) * .5f, 16.f)};
					}
				}
				return out;
			}
		};

		struct Plan : Drops::Planner
		{
			void log(const char *, Run &) {}
			static int steer(World &w, int i, float x)
			{
				float v = vel(w, i).x;
				return Team::sign(x - pos(w, i).x - (tee(w, i)->IsGrounded() ? v : v * std::abs(v) / 3.f), 1.f);
			}
			static void floatAt(World &w, int i, Input &u, float x, float y)
			{
				auto &c = core(w, i);
				auto p = pos(w, i), v = vel(w, i);
				u.m_Direction = steer(w, i, x);
				if(p.y + v.y * 5 + std::max(0.f, v.y) * std::max(0.f, v.y) / 5 > y &&
					(c.m_HookState == HOOK_IDLE || c.m_HookState == HOOK_FLYING ||
						(c.m_HookState == HOOK_GRABBED && c.HookedPlayer() < 0 && c.m_HookPos.y < p.y - 46)))
				{
					u.m_Hook = 1;
				}
			}
			// The rear player can start as soon as the front one clears the ledge.
			// Preserve the staggered descent as a fallback for less favorable phases.
			bool launch(Run &r, const Floor &a, int first, bool together)
			{
				auto &w = *r.world;
				int second = 1 - first;
				float lip = a.dir > 0 ? a.hi : a.lo;
				float x = lip - a.dir * 18.f;
				bool drop = false;
				for(int k = 0; k < 340; ++k)
				{
					Pair u = neutral(w);
					for(int i : {first, second})
					{
						auto p = pos(w, i);
						if(i == second && !drop && tee(w, i)->IsGrounded() &&
							(!together || pos(w, first).y < p.y + 48.f))
							continue;
						if(i == first && drop)
							continue;
						float goal = i == first ? x : lip - a.dir * 15;
						if(p.y < a.top - 177.f && a.dir * (p.x - lip) > 100.f)
						{
							int j = g.f.at(p);
							while(j + g.f.w < (int)g.ids.size() && j / g.f.w < (int)(a.top / 32) - 4 && g.ids[j + g.f.w] == a.src)
								j += g.f.w;
							if(j / g.f.w < (int)(a.top / 32) - 4)
							{
								for(int n = 1; n <= 14; ++n)
								{
									int z = j + a.dir * n;
									if(z < 0 || z + g.f.w >= (int)g.ids.size() || g.ids[z] != a.src)
										break;
									if(g.ids[z + g.f.w] == a.src)
									{
										goal = g.f.center(z).x + a.dir * 32.f;
										break;
									}
								}
							}
							else
							{
								int tile = g.f.at(p), col = tile % g.f.w;
								while(g.f.inside(col - a.dir, tile / g.f.w) && g.ids[col - a.dir + (tile / g.f.w + 1) * g.f.w] == a.src)
									col -= a.dir;
								goal = col * 32.f + 16 + a.dir * 24;
							}
						}
						floatAt(w, i, u[i], goal, a.top - 95);
						if(std::abs(p.x - goal) < 5 && std::abs(vel(w, i).x) < 1.8f && std::abs(goal - lip) < 65)
						{
							if(i == first)
							{
								drop = true;
								u[i] = neutral(tee(w, i)->GetLatestInput());
							}
							else if(drop && tee(w, first)->IsGrounded() && p.y > a.top - 110 && p.y < a.top - 40 && core(w, i).m_HookState == HOOK_IDLE)
								return true;
						}
					}
					if(!advance(r, u) || !at(w, second, a.src))
						return false;
					if(drop && tee(w, first)->IsGrounded() && pos(w, first).y < a.level)
						return false;
				}
				return false;
			}
			// Grab through the aperture. Take the jumper sideways while keeping the
			// frozen player below the shelf, then release for a ballistic thaw.
			bool lift(Run &r, const Floor &a, int first, bool together = false)
			{
				if(!launch(r, a, first, together))
				{
					log("launch failed", r);
					return false;
				}
				log("launch", r);
				int h = 1 - first;
				for(float margin : {32.f, 48.f, 64.f, 20.f, 78.f})
					for(int delay = 0; delay < 26; ++delay)
					{
						if(!time())
							return false;
						Run cand(r);
						auto &w = *cand.world;
						++st.exp;
						bool jump = false, attached = false;
						for(int k = -delay; k < 55; ++k)
						{
							Pair u = neutral(w);
							if(k < 0)
								floatAt(w, h, u[h], (a.dir > 0 ? a.hi : a.lo) - a.dir * 14, a.top - 82);
							else
							{
								if(k == 0 && core(w, h).m_HookState != HOOK_IDLE)
									break;
								Drops::grab(w, h, u[h]);
								if(!u[h].m_Hook)
									break;
								u[h].m_Direction = a.dir;
								if(!jump && vel(w, h).y > 0 && pos(w, h).y > a.top - margin)
								{
									jump = true;
									u[h].m_Jump = 1;
								}
							}
							if(!advance(cand, u) || !at(w, h, a.src))
								break;
							if(k < 0)
								continue;
							if(core(w, h).HookedPlayer() != w.cid(first))
							{
								if(core(w, h).m_HookState == HOOK_FLYING)
									continue;
								break;
							}
							attached = true;
							if(a.dir * (a.thaw - pos(w, first).x) > std::max(0.f, a.dir * vel(w, first).x) * 15 + 52)
								continue;
							Run tail(cand);
							auto &v = *tail.world;
							for(int t = 0; t < 55; t++)
							{
								auto q = neutral(v);
								floatAt(v, h, q[h], a.mid(), a.top - 90);
								if(!advance(tail, q) || !at(v, h, a.src))
									break;
								if(at(v, first, a.dst))
								{
									r = std::move(tail);
									log("thaw", r);
									return true;
								}
								if(tee(v, first)->IsGrounded() || pos(v, first).y > a.level + 25)
									break;
							}
						}
						if(verbose && margin == 32 && attached && delay < 12)
							log("attempt", cand);
					}
				return false;
			}
			// The lower player pulls the other across the next sheet of ice, using
			// the ceiling to stay airborne after letting go of the other player.
			bool recover(Run &r, const Floor &a, int first, const Floor &b)
			{
				int h = 1 - first;
				for(float offset : {0.f, 24.f, 46.f, -24.f, -55.f})
					for(int delay : {2, 5, 0, 10, 16, 21})
					{
						if(!time())
							return false;
						Run cur(r);
						auto &w = *cur.world;
						++st.exp;
						bool dive = false;
						int start = -1;
						for(int t = 0; t < 136 && time(); t++)
						{
							auto p = neutral(w);
							if(!dive)
							{
								floatAt(w, h, p[h], a.mid(), a.top - 90);
								if(std::abs(pos(w, h).x - a.mid()) < 7 && std::abs(vel(w, h).x) < 1.7f)
									dive = true;
							}
							if(dive)
								p[h] = neutral(tee(w, h)->GetLatestInput());
							if(pos(w, h).y >= a.level - 96 && start < 0)
								start = t + delay;
							if(start < 0 || t < start)
							{
								if(t == 0)
									p[first].m_Jump = 1;
								else
									floatAt(w, first, p[first], a.thaw + a.dir * offset, b.top - 112);
							}
							else
							{
								Drops::grab(w, first, p[first]);
								p[first].m_Direction = a.dir;
								if(core(w, first).HookedPlayer() == w.cid(h) && a.dir * vel(w, h).x > 8)
								{
									Run attempt(cur);
									auto &v = *attempt.world;
									for(int k = 0; k < 40 && time(); ++k)
									{
										auto q = neutral(v);
										floatAt(v, first, q[first], b.mid(), b.top - 105);
										if(!advance(attempt, q) || !at(v, first, a.dst))
											break;
										if(pair(v, a.dst))
										{
											r = std::move(attempt);
											log("both", r);
											return true;
										}
										if(tee(v, h)->IsGrounded() && k >= 2)
											break;
									}
								}
							}
							if(!advance(cur, p))
								break;
							if(pair(w, a.dst))
							{
								r = std::move(cur);
								log("both", r);
								return true;
							}
							if(!at(w, first, a.dst) || (!at(w, h, a.src) && pos(w, h).y < a.top))
								break;
						}
					}
				return false;
			}
			// Use separate lanes through the thaw tiles and swing away from the pit.
			bool through(Run &r, const Floor &b, const Drops::Passage &d)
			{
				for(int rear : {0, 1})
					for(float height : {104.f, 86.f, 119.f})
					{
						if(!time())
							return false;
						Run cur(r);
						auto &w = *cur.world;
						++st.exp;
						for(int t = 0; t < 230 && time(); t++)
						{
							auto p = neutral(w);
							for(int i : {0, 1})
							{
								auto z = pos(w, i);
								if(z.y >= b.top)
								{
									p[i].m_Direction = steer(w, i, b.mid() - d.dir * (i == rear ? 211.f : 140.f));
									if(z.y > b.level + 40.f && (z.x - b.mid()) * d.dir > -80.f && vel(w, i).y > 0 && !tee(w, i)->IsGrounded())
									{
										p[i].m_Hook = 1;
										aim(p[i], {-d.dir * 100.f, -48.f});
									}
								}
								else
								{
									float dest = b.mid() + d.dir * (i == rear ? 19.f : -19.f);
									if(z.y >= b.top - 28 && vel(w, i).y > 0 && !(core(w, i).m_Jumped & 2))
										p[i].m_Jump = 1;
									else
										floatAt(w, i, p[i], dest, b.top - height);
									if(std::abs(z.x - dest) < 16 && std::abs(vel(w, i).x) < 4)
										p[i].m_Hook = p[i].m_Jump = 0;
								}
							}
							if(!advance(cur, p))
								break;
							if(pair(w, b.dst) && tee(w, 0)->IsGrounded() && tee(w, 1)->IsGrounded())
							{
								r = std::move(cur);
								log("land", r);
								return true;
							}
							if((tee(w, 0)->IsGrounded() && !Route::available(w, 0)) || (tee(w, 1)->IsGrounded() && !Route::available(w, 1)))
								break;
						}
					}
				return false;
			}
			bool side(Run &r, const Drops::Passage &d)
			{
				float x = d.edge() - d.dir * 32;
				float roof = g.a[d.ice].ty * 32.f;
				int k = g.f.at({x, roof + 16});
				if(k < g.f.w)
					return false;
				while(g.ids[k - g.f.w] != d.source)
				{
					if(!g.f.inside(k % g.f.w - d.dir, k / g.f.w) || g.ids[k - d.dir] != d.source)
						return false;
					k -= d.dir;
				}
				float center = g.f.center(k).x - d.dir * 9;
				int lead = (pos(*r.world, 1).x - pos(*r.world, 0).x) * d.dir < 0;
				for(int j = 0; j < 2; ++j)
				{
					int i = j ? 1 - lead : lead;
					bool ok = false;
					for(float jump : {18.f, 36.f, 55.f, 72.f, 8.f})
						for(float depth : {21.f, 36.f, 15.f, 43.f, 5.f})
						{
							if(ok)
								break;
							if(!time())
								return false;
							Run cur(r);
							auto &w = *cur.world;
							++st.exp;
							float lip = d.edge();
							bool air = false, dive = false;
							for(int t = 0; t < 180 && time(); t++)
							{
								auto p = neutral(w);
								auto z = pos(w, i);
								if(j)
									p[1 - i].m_Direction = steer(w, 1 - i, d.leave() + d.dir * 96.f);
								if(!dive && z.y >= roof + depth)
									dive = true;
								if(!dive)
									p[i].m_Direction = steer(w, i, z.y < roof - 14 ? center : x);
								else
								{
									p[i].m_Direction = d.dir;
									p[i].m_Hook = 1;
									aim(p[i], {d.dir * 100.f, -58.f});
									if(!air && (lip - z.x) * d.dir <= jump)
									{
										air = true;
										p[i].m_Jump = 1;
									}
								}
								if(!advance(cur, p))
									break;
								if(at(w, i, d.target) && tee(w, i)->IsGrounded() && (!j || at(w, 1 - i, d.target)))
								{
									r = std::move(cur);
									ok = true;
									break;
								}
								if(tee(w, i)->IsGrounded() && !Route::available(w, i))
									break;
							}
						}
					if(!ok)
						return false;
					log("side cleared", r);
				}
				return true;
			}
		};

		inline Path plan(World &source, const Map &g, Stat &st, double deadline, bool verbose = false)
		{
			Plan proc{{g, st, deadline, verbose}};
			if(!proc.time() || !tee(source, 0) || !tee(source, 1))
				return {};
			int src = g.here(source, 0);
			if(src < 0 || !proc.pair(source, src))
				return {};
			auto a = Floor::detect(g, src);
			if(a.dst < 0 || !a.dir)
				return {};
			auto b = Floor::detect(g, a.dst);
			if(b.dst < 0 || b.dir)
				return {};
			auto d = Drops::Passage::detect(g, b.dst);
			if(d.target < 0)
				return {};
			auto e = Drops::Passage::detect(g, d.target);
			if(e.target < 0)
				return {};
			int first = pos(source, 1).y > pos(source, 0).y + 2 || (std::abs(pos(source, 1).y - pos(source, 0).y) <= 2 && a.dir * (pos(source, 1).x - pos(source, 0).x) > 0);
			for(bool together : {true, false})
			{
				if(!proc.time())
					return {};
				Run r(source);
				if(!proc.lift(r, a, first, together) || !proc.recover(r, a, first, b) || !proc.through(r, b, d))
					continue;
				if(!proc.descent(r, d) || !proc.side(r, e))
					continue;
				Run replay(source);
				for(auto &p : r.path)
					if(!proc.advance(replay, p))
						return {};
				if(!Route::same(*r.world, *replay.world) || !proc.pair(*replay.world, e.target) || !proc.time())
					return {};
				return std::move(r.path);
			}
			return {};
		}
	} // namespace Delta

	namespace Travel
	{
		using namespace Team;

		struct Branch
		{
			int parent = 0, duration = 0, tick = 0;
			Pair input{};
			float distance = INF;
			Progress clocks;
		};
		struct Entry
		{
			Ptr world;
			uint64_t key;
			int id, tick;
			float score;
			bool operator<(const Entry &b) const { return score != b.score ? score < b.score : id < b.id; }
		};
		struct Stats
		{
			int waits = 0, coasts = 0, discarded = 0, alternatives = 0, terminal = 0, offers = 0, evicted = 0, failed = 0;
			int climbs = 0, runs = 0, rises = 0, flights = 0;
			int corners = 0, walks = 0, chimneys = 0, shafts = 0;
			int crossings = 0, launches = 0;
			int rungs = 0, approaches = 0;
			int slopes = 0, tows = 0;
			int ferries = 0, rides = 0;
			int turns = 0, descents = 0, highClimbs = 0;
		};
		struct Output
		{
			Path path;
			float dist = INF;
			int used = 0;
			bool both = false;
			Progress clocks;
		};
		struct Frontier
		{
			std::multiset<Entry> queue;
			std::unordered_map<uint64_t, std::pair<int, int>> labels;
			std::vector<Branch> nodes;
			int best = 0, deepest = 0, since = 0;
			float initial = 0, record = INF, interest = INF;
			int tries = 0;
			Path path(int id) const
			{
				Path result(nodes[id].tick);
				for(; id; id = nodes[id].parent)
				{
					auto &b = nodes[id];
					std::fill_n(result.begin() + b.tick - b.duration, b.duration, b.input);
				}
				return result;
			}
		};
		struct Planner
		{
			const Field &f;
			Stat &st;
			double limit;
			Stats stats;
			Search memory{f, st, limit, false};
			int width = 480, budget = 450, variant = 0, seed = 0, verbose = 0;
			int exactWait = 0;
			std::function<void(const Output &)> progress;
			std::map<int, int> lastRise;
			Rooms::Map graph{f};
			std::vector<Chimney::Shaft> shafts;
			std::map<int, int> lastWalk;
			std::map<int, std::vector<Rungs::Gate>> stairs;
			std::unordered_set<uint64_t> prepared;
			std::optional<Traverse::detail::Map> crossing;
			static float left(const State &s, const Progress &clock)
			{
				float d = 0;
				for(int i : {0, 1})
					if(!clock.finished(i))
						d = std::max(d, std::max(1.f, s.a[i].m.d));
				return d;
			}
			bool valid(World &w)
			{
				for(int i : {0, 1})
				{
					auto p = pos(w, i);
					if(!std::isfinite(p.x) || !std::isfinite(p.y) || f.dist[f.at(p)] >= INF * .5f)
						return false;
				}
				return true;
			}
			int status(World &w) { return int(!available(w, 0)) + 2 * int(!available(w, 1)); }
			bool move(World &w, const Pair &p, int &dt, int duration, bool coast, Progress &clock)
			{
				int before = status(w);
				bool hit = (p[0].m_Fire | p[1].m_Fire) & 1;
				if(coast)
					++stats.coasts;
				for(;;)
				{
					auto a = capture(w, 0), b = capture(w, 1);
					applyTick(w, p);
					++dt;
					++st.sim;
					if(w.invalid || !valid(w))
						return false;
					clock.observe(w);
					if(clock.both())
					{
						++stats.terminal;
						return true;
					}
					int after = status(w);
					if(after)
						++st.frozen;
					if(after == 3)
					{
						if(before != 3)
						{
							++stats.waits;
							if(!exactWait)
								return true;
							before = 3;
						}
						if(dt >= 205)
						{
							++stats.discarded;
							return false;
						}
						if(dt > 7 && tee(w, 0)->IsGrounded() && tee(w, 1)->IsGrounded() && f.ice[f.at(pos(w, 0))] && f.ice[f.at(pos(w, 1))] && length(vel(w, 0)) < .5f && length(vel(w, 1)) < .5f)
						{
							++stats.discarded;
							return false;
						}
						continue;
					}
					if(coast || dt >= duration || hit || after != before || change(a.m_Net, core(w, 0)) || change(b.m_Net, core(w, 1)))
						return true;
				}
			}
			uint64_t key(World &w, const State &s) const
			{
				auto h = combined(w, 0, f, true);
				if(s.usable < 2)
				{
					for(int i : {0, 1})
						if(s.a[i].freeze)
						{
							auto &a = s.a[i];
							h = mix(h, a.cell);
							h = mix(h, std::min(a.freeze, 10));
							if(a.m.tight)
							{
								h = mix(h, (int)a.p.x);
								h = mix(h, (int)a.p.y);
							}
						}
				}
				return h;
			}
			float rank(const State &s, int t, int mode) const
			{
				float u = s.eval(f, mode);
				if(!s.usable)
				{
					float drop = 0;
					for(auto &a : s.a)
						drop += std::clamp(a.projection * 6.f, -10.f, 80.f);
					u -= 120.f + .4f * drop;
				}
				return u + (mode == 2 ? .38f : mode == 1 ? 1.3f :
									   1.65f) *
						   t;
			}
			uint64_t tag(World &w, const State &s, const Progress &c) const
			{
				auto hash = key(w, s);
				if(c.flags() != 12)
					hash = mix(hash, c.flags());
				return hash;
			}
			void initialize(Frontier &q, World &origin, const Progress &clock)
			{
				State s(f, origin);
				q.initial = q.record = q.interest = left(s, clock);
				q.nodes.reserve(6000);
				q.nodes.push_back({});
				q.nodes.back().distance = s.dist;
				q.nodes.back().clocks = clock;
				auto k = tag(origin, s, clock);
				q.labels[k] = {0, 0};
				q.queue.insert({memory.clone(origin), k, 0, 0, s.dist});
			}
			void clear(Frontier &q)
			{
				while(!q.queue.empty())
				{
					auto a = q.queue.extract(q.queue.begin());
					memory.discard(a.value().world);
				}
			}
			bool viable(const State &s, World &w) const
			{
				if(!s.ready)
					return false;
				for(int i : {0, 1})
				{
					auto &a = s.a[i];
					int j = f.at(a.p + a.v);
					if(f.tele[j] && f.dist[j] > a.m.d + 64.f)
						return false;
					if(f.ice[j] && a.m.tight && dot(a.m.flow, a.v) < 5.f)
						return false;
				}
				return true;
			}
			Output find(World &origin, float stride, int mode, int steps, int salt, const Progress &clock)
			{
				Frontier q;
				initialize(q, origin, clock);
				World work;
				const float target = std::max(.01f, q.initial - stride);
				int end = st.exp + steps, begin = st.exp;
				memory.mode = mode;
				bool win = false;
				int tt = 0;
				while(st.exp < end && !q.queue.empty() && st.sec() < limit && !win)
				{
					auto handle = q.queue.extract(q.queue.begin());
					auto &parent = handle.value();
					auto old = q.labels.find(parent.key);
					if(old != q.labels.end() && old->second.second != parent.id)
					{
						memory.discard(parent.world);
						continue;
					}
					auto &w = *parent.world;
					State cur(f, w);
					++st.exp;

					q.since++;
					if(cur.dist < q.interest - 24)
					{
						q.interest = cur.dist;
						q.since = 0;
					}
					bool coast = cur.usable == 0;
					const auto base = q.nodes[parent.id].clocks;
					auto gen = [&](const Pair &p, int span) {
						reset(work, w);
						int n = 0;
						++stats.offers;
						auto clocks = base;
						if(!move(work, p, n, span, coast, clocks))
							return true;
						State now(f, work);
						int t = parent.tick + n;
						float remain = left(now, clocks);
						if(remain > q.initial + 560 || t > int(stride * .5f + 500))
							return true;
						bool validEnd = viable(now, work);

						bool better = validEnd && remain < q.record;
						bool finish = clocks.both();
						float value = rank(now, t, mode);
						if(clocks.flags() & 3)
						{
							int active = clocks.finished(0) ? 1 : 0;
							value = remain + 1.3f * t - 5.f * now.a[active].projection - 100;
						}
						if(!better && !finish && q.queue.size() >= (size_t)width && q.queue.rbegin()->score <= value)
							return true;
						uint64_t k = tag(work, now, clocks);
						auto it = q.labels.find(k);
						if(!better && !finish && it != q.labels.end() && it->second.first <= t)
							return true;
						int id = (int)q.nodes.size();
						q.nodes.push_back({parent.id, n, t, p, remain, clocks});
						++st.job.nodes;

						if(better || finish)
						{
							q.record = remain;
							q.best = id;
							tt = t;
						}
						if((better && remain <= target) || finish)
						{
							win = true;
							return false;
						}
						q.labels[k] = {t, id};
						q.queue.insert({memory.clone(work), k, id, t, value});
						if(q.queue.size() > (size_t)width)
						{
							auto ev = q.queue.extract(std::prev(q.queue.end()));
							auto &e = ev.value();
							auto label = q.labels.find(e.key);
							if(label != q.labels.end() && label->second.second == e.id)
								q.labels.erase(label);
							memory.discard(e.world);
							++stats.evicted;
						}
						return true;
					};
					if(coast)
						gen(neutral(w), 1);
					else
					{
						int r = st.exp - begin + salt;
						Options a(w, f, cur, 0, mode, r), b(w, f, cur, 1, mode, r);
						if(base.finished(0))
							a.v = {{neutral(tee(w, 0)->GetLatestInput()), 0, false, false}};
						if(base.finished(1))
							b.v = {{neutral(tee(w, 1)->GetLatestInput()), 0, false, false}};
						int duration = mode == 1 ? 3 : 5;
						if(salt)
							duration = std::array<int, 6>{4, 7, 5, 3, 6, 5}[(salt + st.exp - begin) % 6];
						if(salt > 0 && cur.usable == 2)
						{
							for(auto *o : {&a, &b})
							{
								int count = std::min(5, (int)o->v.size());
								if(count > 1 && r % 3 == 1)
									std::swap(o->v[0], o->v[(salt + r / 3) % count]);
							}
						}
						memory.enumerate(a, b, r, cur.slow, [&](const Pair &p) { return gen(p, duration); });
					}
					memory.discard(parent.world);
				}
				Output out;
				out.path = q.path(q.best);
				out.dist = q.record;
				out.used = st.exp - begin;
				out.clocks = q.nodes[q.best].clocks;
				out.both = out.clocks.both();

				clear(q);
				reset(work, origin);
				auto replay = clock;
				replay.replay(work, out.path);
				if(!(replay.sameClocks(out.clocks) && left(State(f, work), replay) == out.dist))
					return {};
				return out;
			}
			struct Point
			{
				Ptr w;
				int tick = 0, tries = 0;
				float d = 0;
				Progress clocks;
				std::unordered_set<uint64_t> seen;
			};
			bool macro(World &w, const Progress &c, const Path &p, Output &out, float bound)
			{
				if(p.empty())
					return false;
				auto checkWorld = memory.clone(w);
				auto cc = c;
				for(const auto &input : p)
				{
					applyTick(*checkWorld, input);
					++st.sim;
					if(checkWorld->invalid || !valid(*checkWorld))
					{
						memory.discard(checkWorld);
						return false;
					}
					cc.observe(*checkWorld);
					if(cc.both() && &input != &p.back())
					{
						memory.discard(checkWorld);
						return false;
					}
				}
				State state(f, *checkWorld);
				float d = left(state, cc);
				bool ok = cc.both() || (d < bound - 45.f && state.ready);
				if(ok)
				{
					out.path = p;
					out.dist = d;
					out.clocks = cc;
					out.both = cc.both();
				}
				memory.discard(checkWorld);
				return ok;
			}
			bool lift(Point &point, Output &out)
			{
				if(out.both || point.clocks.flags() != 12)
					return false;
				auto w = memory.clone(*point.w);
				Path best, lead;
				int gate = -1, first = -1;
				auto attempt = [&](World &v, const Path &prefix) {
					if(st.sec() >= limit || Climb::detect(v).empty())
						return;
					auto climb = Climb::solve(v, {18000, 350});
					st.sim += climb.steps;
					++stats.runs;
					if(!climb.success || (!best.empty() && best.size() <= prefix.size() + climb.path.size()))
						return;
					auto path = prefix;
					path.insert(path.end(), climb.path.begin(), climb.path.end());
					Output candidate;
					if(!macro(*point.w, point.clocks, path, candidate, std::min(point.d, out.dist)))
						return;
					gate = (int)prefix.size();
					best = std::move(path);
				};
				for(int t = 0; t <= (int)out.path.size() && st.sec() < limit; ++t)
				{
					bool floor = false;
					for(int i : {0, 1})
						floor |= f.thaw[f.at(pos(*w, i))] && tee(*w, i)->IsGrounded() && available(*w, i);
					if(floor)
					{
						attempt(*w, lead);
						if(first < 0 && status(*w) != 0)
						{
							first = t;
							for(int dir : {-1, 0, 1})
							{
								auto v = memory.clone(*w);
								auto pad = lead;
								for(int j = 0; j < 16 && status(*v); ++j)
								{
									auto u = neutral(*v);
									for(int i : {0, 1})
										if(available(*v, i))
											u[i].m_Direction = dir;
									applyTick(*v, u);
									++st.sim;
									pad.push_back(u);
									if(!valid(*v))
										break;
									if(!Climb::detect(*v).empty())
									{
										attempt(*v, pad);
										break;
									}
								}
								memory.discard(v);
							}
						}
					}
					if(!best.empty() || t == (int)out.path.size())
						break;
					applyTick(*w, out.path[t]);
					lead.push_back(out.path[t]);
				}
				memory.discard(w);
				if(best.empty())
					return false;
				if(!(macro(*point.w, point.clocks, best, out, point.d)))
					return {};
				++stats.climbs;

				return true;
			}
			bool rise(Point &point, Output &out)
			{
				if(out.both || point.clocks.flags() != 12)
					return false;
				auto w = memory.clone(*point.w);
				for(int j = 0; j <= (int)out.path.size() && st.sec() < limit; ++j)
				{
					if(j)
						applyTick(*w, out.path[j - 1]);
					if(status(*w) || distance(pos(*w, 0), pos(*w, 1)) > 112.f)
						continue;
					if(tee(*w, 0)->GetReloadTimer() || tee(*w, 1)->GetReloadTimer())
						continue;
					auto shaft = Rise::detect(*w, f);
					if(!shaft || shaft.shelf < 4 || shaft.score < 220.f)
						continue;
					int key = shaft.lip * f.w + shaft.left;
					int tick = w->offset();
					if(auto it = lastRise.find(key); it != lastRise.end() && tick >= it->second && tick - it->second < 20)
						continue;
					const float side = std::max(std::abs(shaft.lane(pos(*w, 0).x) - pos(*w, 0).x), std::abs(shaft.lane(pos(*w, 1).x) - pos(*w, 1).x));
					if(side > 125.f || f.dist[(shaft.lip - 1) * f.w + shaft.left] > high(f, *w) - 180.f)
						continue;
					lastRise[key] = tick;
					Rise::Options options;
					options.maxSim = 15500;
					// A short shelf ending in a wall does not have a rolling exit.
					int col = round_to_int(shaft.edge / 32.f) + (shaft.side < 0 ? -1 : 0) + shaft.side * shaft.shelf;
					if(shaft.shelf * 32 < options.exitPixels && f.inside(col, shaft.lip - 1) && f.wall[(shaft.lip - 1) * f.w + col])
					{
						options.exitPixels = 0;
						options.maxSim = 26000;
					}
					Rise::Report report;
					auto tail = Rise::plan(*w, f, options, &report);
					st.sim += report.simulated + report.checked;
					++stats.flights;

					if(tail.empty())
						continue;
					Path both(out.path.begin(), out.path.begin() + j);
					both.insert(both.end(), tail.begin(), tail.end());
					if(!macro(*point.w, point.clocks, both, out, std::min(point.d, out.dist)))
						continue;
					++stats.rises;
					memory.discard(w);
					return true;
				}
				memory.discard(w);
				return false;
			}
			bool glide(Point &point, Output &out)
			{
				if(out.both || point.clocks.flags() != 12)
					return false;
				auto &start = *point.w;
				if(!((mask(start, 0) | mask(start, 1)) & (1 << WEAPON_GRENADE)))
					return false;
				auto w = memory.clone(start);
				Path best;
				int gate = 0, launch = 0, tries = 0;
				for(int j = 0; j <= (int)out.path.size() && st.sec() < limit; ++j)
				{
					if(j)
						applyTick(*w, out.path[j - 1]);
					if(status(*w) || distance(pos(*w, 0), pos(*w, 1)) > 198.f)
						continue;
					if(!(tee(*w, 0)->IsGrounded() || tee(*w, 1)->IsGrounded()))
						continue;
					auto g = Glide::detect(f, pos(*w, State(f, *w).slow), 8);
					if(!g.straight() || g.dx < 5 || g.dx > 14)
						continue;
					bool near = true;
					for(int i : {0, 1})
					{
						auto p = pos(*w, i);
						if(g.distance(p) > 1 || g.distance(p) < -245.f || std::abs(p.y - g.ground) > 32.f || tee(*w, i)->GetReloadTimer() > 6)
							near = false;
					}
					if(!near || graph.here(*w, 0) != graph.here(*w, 1) || graph.here(*w, 0) == graph.ids[g.exit])
						continue;
					auto key = Team::mix(tag(*w, State(f, *w), point.clocks), g.entry);
					if(!prepared.insert(key).second)
						continue;
					++stats.launches;
					++tries;
					Glide::Budget b{st, std::min(limit, st.sec() + 1.25), verbose > 2};
					auto tail = Glide::straight(*w, f, g, b);

					if(!tail.empty() && (best.empty() || j + tail.size() < best.size()))
					{
						Path both(out.path.begin(), out.path.begin() + j);
						Glide::add(both, tail);
						Output test;
						if(macro(start, point.clocks, both, test, std::min(point.d, out.dist)))
						{
							best = std::move(both);
							gate = g.entry;
							launch = j;
						}
					}
					if(tries >= 4 || (!best.empty() && tries >= 2))
						break;
				}
				memory.discard(w);
				if(best.empty())
					return false;
				if(!(macro(start, point.clocks, best, out, point.d)))
					return {};
				++stats.crossings;

				return true;
			}
			bool descent(Point &point, Output &out)
			{
				auto &w = *point.w;
				if(out.both || point.clocks.flags() != 12 || status(w) ||
					!((mask(w, 0) | mask(w, 1)) & (1 << WEAPON_GRENADE)))
					return false;
				const int id = graph.here(w, 0);
				if(id < 0 || graph.here(w, 1) != id)
					return false;
				auto exits = Rooms::Elbow::detect(graph, id);
				auto cost = [&](const Rooms::Elbow &e) { return f.dist[e.y * f.w + e.col + e.dir]; };
				std::stable_sort(exits.begin(), exits.end(), [&](const auto &a, const auto &b) { return cost(a) < cost(b); });
				for(auto e : exits)
				{
					if(cost(e) > point.d - 45 || point.d - cost(e) > 3600 || st.sec() >= limit)
						continue;
					int tick = w.offset(), key = e.col + e.y * f.w;
					bool atMouth = true;
					for(int p : {0, 1})
						if(std::abs(pos(w, p).x - e.x()) > 55 || pos(w, p).y > e.approach())
							atMouth = false;
					if(auto i = lastWalk.find(key); i != lastWalk.end() && tick >= i->second && tick - i->second < (atMouth ? 3 : 35))
						continue;
					lastWalk[key] = tick;
					Rooms::Ledger ledger;
					ledger.maxSteps = 52000;
					ledger.verbose = verbose > 2;
					// Walk already bounds the two approaches and native arrangements by work.
					// The shared deadline still cancels an unfinished approach.
					int before = st.exp;
					Rooms::Walk plan{graph, e, ledger, st, limit};
					auto path = plan.solve(w);
					st.sim += ledger.steps + ledger.walk;
					++stats.walks;

					if(!macro(w, point.clocks, path, out, point.d))
						continue;

					++stats.corners;
					return true;
				}
				return false;
			}
			bool chimney(Point &point, Output &out)
			{
				if(out.both || point.clocks.flags() != 12)
					return false;
				auto &w = *point.w;
				for(auto &s : shafts)
				{
					if(f.dist[(s.top - 1) * f.w + s.col] > point.d - 150.f)
						continue;
					bool near = true;
					for(int p : {0, 1})
					{
						vec2 v = pos(w, p);
						if(v.y > s.floor() + 14 || v.y < (s.bottom - 2) * 32 || std::abs(v.x - s.x()) > 1000)
							near = false;
					}
					if(!near)
						continue;
					Chimney::Stats report;
					auto path = Chimney::plan(w, &report);
					st.sim += report.simulated;
					++stats.shafts;
					if(!macro(w, point.clocks, path, out, point.d))
						continue;

					++stats.chimneys;
					return true;
				}
				return false;
			}
			bool ladder(Point &point, Output &out)
			{
				if(out.both || point.clocks.flags() != 12)
					return false;
				auto &src = *point.w;
				int area = graph.here(src, 0);
				if(area < 0 || area != graph.here(src, 1) || graph.a[area].kind != 1)
					return false;
				if(!stairs.count(area))
					stairs.emplace(area, Rungs::detect(graph, area));
				for(auto &e : stairs[area])
				{
					bool near = true;
					for(int i : {0, 1})
					{
						auto p = pos(src, i);
						if(e.y(p) < 4 || e.y(p) > e.bottom() + 12 || std::abs(e.x(p)) > e.width() + 1160)
							near = false;
					}
					if(!near || st.sec() >= limit)
						continue;
					auto key = Team::mix(tag(src, State(f, src), point.clocks), uint64_t(e.id) + f.dist.size());
					if(!prepared.insert(key).second)
						continue;
					Rungs::Report report;
					report.verbose = verbose > 3;
					Rungs::Engine engine{graph, e, report, st, std::min(limit, st.sec() + .85)};
					++stats.approaches;
					auto p = engine.solve(src);

					if(!macro(src, point.clocks, p, out, point.d))
						continue;
					++stats.rungs;

					return true;
				}
				return false;
			}
			bool slope(Point &point, Output &out)
			{
				if(out.both || point.clocks.flags() != 12 || st.sec() >= limit)
					return false;
				auto &src = *point.w;
				const auto c = Slope::detect(src, graph);
				if(!c.valid())
					return false;
				for(int i : {0, 1})
				{
					auto v = pos(src, i);
					if(std::abs(c.x(v) - c.lip) > 158.f || std::abs(v.y - c.mouth) > 124.f)
						return false;
				}
				auto key = Team::mix(tag(src, State(f, src), point.clocks), uint64_t(c.ice) + 2 * f.dist.size());
				if(!prepared.insert(key).second)
					return false;
				++stats.tows;
				Slope::Planner plan{graph, st, std::min(limit, st.sec() + 1.1), verbose > 2};
				auto p = plan.search(src);

				if(!macro(src, point.clocks, p.path, out, point.d))
					return false;
				++stats.slopes;

				return true;
			}
			bool ferry(Point &point, Output &out)
			{
				if(out.both || point.clocks.flags() != 12 || st.sec() >= limit)
					return false;
				auto &src = *point.w;
				int id = graph.here(src, 0);
				if(id < 0 || id != graph.here(src, 1) || status(src))
					return false;
				for(int ice : graph.shortcuts(id))
				{
					auto c = Ferry::Crossing::detect(src, graph, id, ice);
					if(c.ice < 0 || f.dist[f.at({c.x(c.width + 16), c.floor})] > point.d - 48)
						continue;
					if(std::max(std::abs(c.at(pos(src, 0))), std::abs(c.at(pos(src, 1)))) > 900)
						continue;
					auto key = Team::mix(tag(src, State(f, src), point.clocks), uint64_t(ice) + 3 * f.dist.size());
					if(!prepared.insert(key).second)
						continue;
					++stats.rides;
					auto p = Ferry::plan(src, graph, st, std::min(limit, st.sec() + 2.5), ice, verbose > 2);

					if(!macro(src, point.clocks, p, out, point.d))
						continue;
					++stats.ferries;

					return true;
				}
				return false;
			}
			bool switchback(Point &point, Output &out)
			{
				if(point.clocks.flags() != 12 || st.sec() >= limit)
					return false;
				auto &src = *point.w;
				int id = graph.here(src, 0);
				if(id < 0 || id != graph.here(src, 1) || status(src))
					return false;
				auto e = Switchback::Gate::detect(graph, id, src);
				if(e.source < 0 || f.dist[f.at(e.exit)] > point.d - 48)
					return false;
				if(std::max(distance(pos(src, 0), e.mouth), distance(pos(src, 1), e.mouth)) > 1400)
					return false;
				++stats.descents;
				auto path = Switchback::solve(src, graph, st, limit, verbose > 2);

				if(!macro(src, point.clocks, path, out, point.d))
					return false;
				++stats.turns;

				return true;
			}
			bool tall(Point &point, Output &out)
			{
				if(point.clocks.flags() != 12 || st.sec() >= limit)
					return false;
				auto &src = *point.w;
				Tall::Shaft shaft;
				if(!shaft.find(src) || !Tall::eligible(src, shaft))
					return false;
				Tall::Stats report;
				auto path = Tall::plan(src, report);
				st.sim += report.ticks;

				if(!macro(src, point.clocks, path, out, point.d))
					return false;
				++stats.highClimbs;

				return true;
			}
			bool arch(Point &point, Output &out)
			{
				if(point.clocks.flags() != 12 || st.sec() >= limit)
					return false;
				auto &w = *point.w;
				if(status(w))
					return false;
				auto h = Arch::detect(w, graph);
				if(h.shape != Arch::Shape::Arch)
					return false;
				for(int i : {0, 1})
				{
					float run = h.right - h.x(pos(w, i));
					if(run < 90 || run > 960 || std::abs(pos(w, i).y - h.enter) > 560)
						return false;
				}
				auto r = Arch::solve(w, graph, st, std::min(limit, st.sec() + 1.25));

				if(!macro(w, point.clocks, r.path, out, point.d))
					return false;

				return true;
			}
			bool passage(Point &point, Output &out)
			{
				if(point.clocks.flags() != 12 || st.sec() >= limit)
					return false;
				auto &w = *point.w;
				int id = graph.here(w, 0);
				if(id < 0 || id != graph.here(w, 1) || graph.a[id].kind != 1 || status(w))
					return false;
				const int tick = w.offset();
				const double begin = st.sec();
				auto until = [&](double seconds) { return std::min(limit, begin + seconds); };
				auto accept = [&](const char *name, const Path &p) {
					bool ok = macro(w, point.clocks, p, out, point.d);

					return ok;
				};
				auto h = Undercut::Gate::detect(graph, id);
				if(h.from >= 0)
				{
					Undercut::Planner planner{graph, h, st, until(.5), verbose > 2};
					if(accept("undercut", planner.solve(w)))
						return true;
				}
				if(crossing)
				{
					const auto &c = *crossing;
					auto near = [&](int i) {
						auto p = pos(w, i);
						return (p.x >= (c.wall - 12) * 32 && p.x < c.first * 32 && p.y >= 32 && p.y <= (c.floor + 3) * 32) ||
						       (p.x >= (c.partition - 2) * 32 && p.x < c.right * 32 && p.y >= (c.shelf + 35) * 32 && p.y <= (c.shelf + 45) * 32);
					};
					if(near(0) && near(1))
					{
						Traverse::Stats result;
						auto p = Traverse::plan(w, result);
						st.sim += result.simulated + result.replayed;
						st.exp += result.trials;

						if(accept("traverse", p))
							return true;
					}
				}
				Summit::Section top;
				if(top.find(graph, id) && accept("summit", Summit::solve(w, graph, st, until(2.), verbose > 2)))
					return true;
				if(Veil::Layout::find(graph, id).a.from >= 0 && accept("veil", Veil::plan(w, graph, st, until(1.), verbose > 2)))
					return true;
				Pier::Shape tube;
				if(tube.detect(graph, id) && accept("pier", Pier::plan(w, graph, st, until(12.), verbose > 2)))
					return true;
				auto floor = Delta::Floor::detect(graph, id);
				if(floor.dst >= 0 && floor.dir && accept("delta", Delta::plan(w, graph, st, until(.7), verbose > 2)))
					return true;
				return false;
			}
			bool drops(Point &point, Output &out)
			{
				if(point.clocks.flags() != 12 || st.sec() >= limit)
					return false;
				auto &w = *point.w;
				int id = graph.here(w, 0);
				if(id < 0 || id != graph.here(w, 1) || status(w))
					return false;
				int room = id;
				for(int n = 0; n < 2 && Drops::Well::detect(graph, room).room < 0; ++n)
				{
					auto d = Drops::Passage::detect(graph, room);
					if(d.target < 0)
						return false;
					room = d.target;
				}
				auto well = Drops::Well::detect(graph, room);
				if(well.room < 0 || f.dist[well.tile] > point.d - 45)
					return false;
				Drops::Result info;
				auto path = Drops::plan(w, graph, st, limit, true, &info, verbose > 2);
				if(!macro(w, point.clocks, path, out, point.d))
					return false;

				return true;
			}
			bool arc(Point &point, Output &out)
			{
				if(point.clocks.flags() != 12 || st.sec() >= limit)
					return false;
				auto &w = *point.w;
				int id = graph.here(w, 0);
				if(id < 0 || id != graph.here(w, 1) || status(w))
					return false;
				for(auto &gate : Landing::detect(graph, id))
				{
					auto shaft = Upwell::Shaft::detect(graph, gate.to);
					if(shaft.ice < 0 || shaft.to == id)
						continue;
					Arc::Search search{graph, gate, st, limit, verbose > 2};
					if(!search.b.detect(graph, gate))
						continue;
					auto path = search.solve(w);

					if(path.empty())
						continue;
					auto v = memory.clone(w);
					play(*v, path);
					st.sim += path.size();
					auto up = Upwell::plan(*v, graph, st, limit, shaft.ice, verbose > 2);
					memory.discard(v);
					if(up.empty())
						continue;
					path.insert(path.end(), up.begin(), up.end());
					if(!macro(w, point.clocks, path, out, point.d))
						continue;

					return true;
				}
				return false;
			}
			Output solve(World &origin, int rounds, const Progress &clock)
			{
				shafts = Chimney::detect(*origin.Collision());
				crossing.emplace(Traverse::detail::Map{*origin.Collision()});
				if(!crossing->read())
					crossing.reset();
				Output out;
				Path path;
				std::vector<Point> stack;
				auto push = [&](World &w, const Progress &c) {Point d;d.tick=(int)path.size();d.w=memory.clone(w);d.clocks=c;d.d=left(State(f,w),c);stack.push_back(std::move(d)); };
				push(origin, clock);
				out.dist = stack.back().d;
				out.clocks = clock;
				out.both = clock.both();
				if(out.both)
					return out;
				float anchor = out.dist;
				int stalled = 0, retries = 0;
				// A full stride that needed a fallback can leave the pair committed to a bad exit.
				// Keep its parent, including the exact joint world, even after ordinary backtracking.
				Point fork;
				Path prefix;
				std::unordered_set<uint64_t> repeated;
				for(int iter = 0; iter < rounds && st.sec() < limit; iter++)
				{
					if(stalled >= 22 || stack.empty())
					{
						if(!fork.w || fork.d > out.dist + 1700)
							break;

						for(auto &node : stack)
							memory.discard(node.w);
						stack.clear();
						stack.push_back(std::move(fork));
						path = std::move(prefix);
						retries = stalled = 0;
						lastRise.clear();
						lastWalk.clear();
						prepared.clear();
					}
					auto &point = stack.back();
					int opt = point.tries++;
					if(opt >= 6 || point.d > out.dist + 1700)
					{
						memory.discard(point.w);
						stack.pop_back();
						++stats.alternatives;
						if(!stack.empty())
							path.resize(stack.back().tick);
						continue;
					}
					int salt = opt == 0 ? seed : seed + opt * 31 + retries * 7;
					int mode = std::array<int, 6>{0, 1, 2, 0, 2, 1}[opt];
					if(variant)
						mode = (mode + variant) % 3;
					float span = std::array<float, 6>{475.f, 425.f, 570.f, 780.f, 310.f, 690.f}[opt];
					Output step;
					if(opt || !(passage(point, step) || descent(point, step) || chimney(point, step) || ladder(point, step) || slope(point, step) || ferry(point, step) || arch(point, step) || drops(point, step) || arc(point, step) || switchback(point, step) || tall(point, step)))
					{
						step = find(*point.w, span, mode, budget, salt, point.clocks);
						if(opt == 0 && !lift(point, step) && !rise(point, step))
							glide(point, step);
					}
					if(step.path.empty() || (!step.both && step.dist > point.d - 45.f))
					{
						++stats.failed;
						++stalled;
						++retries;
						continue;
					}
					auto child = memory.clone(*point.w);
					play(*child, step.path);
					State now(f, *child);
					if(!point.seen.insert(tag(*child, now, step.clocks)).second)
					{
						memory.discard(child);
						++stalled;
						++retries;
						continue;
					}
					if(step.dist < out.dist - 16.f || step.both)
					{
						if(step.dist < anchor - 100)
						{
							anchor = step.dist;
							stalled = 0;
						}

						out.path = path;
						out.path.insert(out.path.end(), step.path.begin(), step.path.end());
						out.dist = step.dist;
						out.clocks = step.clocks;
						out.both = step.both;
						if(progress)
							progress(out);
						if(step.both)
							break;
					}
					if(opt > 0 && retries > opt && step.dist <= point.d - span && step.dist <= out.dist &&
						repeated.insert(tag(*point.w, State(f, *point.w), point.clocks)).second)
					{
						if(fork.w)
							memory.discard(fork.w);
						fork = {};
						fork.tick = point.tick;
						fork.w = memory.clone(*point.w);
						fork.d = point.d;
						fork.clocks = point.clocks;
						prefix = path;
					}
					path.insert(path.end(), step.path.begin(), step.path.end());
					push(*child, step.clocks);
					memory.discard(child);
					if(stack.size() > 12)
					{
						memory.discard(stack.front().w);
						stack.erase(stack.begin());
					}
				}
				out.used = st.exp;
				return out;
			}
		};
	}

	namespace Overlap
	{
		using namespace Duo;
		struct Idle
		{
			int begin, end, actor;
			int size() const { return end - begin; }
		};
		struct Snapshot
		{
			Ptr w;
			Times clock;
			int t;
		};
		struct Mark
		{
			vec2 p, v;
			int freeze, grabbed, jump, weapon;
			explicit Mark(World &w, int i) : p(pos(w, i)), v(vel(w, i)), freeze(tee(w, i)->m_FreezeTime), grabbed(core(w, i).HookedPlayer()), jump(core(w, i).m_Jumped), weapon(core(w, i).m_ActiveWeapon) {}
			bool follows(World &w, int i) const
			{
				return p == pos(w, i) && v == vel(w, i) && freeze == tee(w, i)->m_FreezeTime && grabbed == core(w, i).HookedPlayer() && jump == core(w, i).m_Jumped && weapon == core(w, i).m_ActiveWeapon;
			}
		};
		struct Cut
		{ int a, b, n; };
		struct Stats
		{
			int spans = 0, trials = 0, verified = 0, accepted = 0, saved = 0, sim = 0;
		};

		inline bool quiet(World &w, int i, const Input &next)
		{
			auto *ch = tee(w, i);
			auto &in = ch->GetLatestInput();
			auto &c = core(w, i);
			return !ch->m_FreezeTime && !c.m_DeepFrozen && ch->IsGrounded() && c.m_HookState == HOOK_IDLE &&
			       core(w, 1 - i).HookedPlayer() < 0 && std::abs(c.m_Vel.x) <= .1f && std::abs(c.m_Vel.y) <= .5f &&
			       !next.m_Hook && !next.m_Jump && !next.m_Direction && !(next.m_Fire & 1) && !next.m_WantedWeapon &&
			       next.m_Fire == in.m_Fire && next.m_NextWeapon == in.m_NextWeapon && next.m_PrevWeapon == in.m_PrevWeapon;
		}

		// Each stream keeps its own input order. Reject shifts that change a trajectory
		// between the two idle windows. Verify the remaining joint suffix for every edit.
		inline Stats compress(const World &root, Path &path, Times &clocks, double seconds, bool verbose = false)
		{
			Stats s;
			if(!clocks.both() || seconds <= 0)
				return s;
			auto begin = Clock::now();
			auto w = copy(root);
			std::vector<Snapshot> checkpoints;
			std::vector<std::array<Mark, 2>> timeline;
			std::vector<Idle> spans;
			int start[2] = {-1, -1};
			Times stamp;
			const int size = (int)path.size();
			timeline.reserve(size + 1);
			for(int t = 0; t <= size; t++)
			{
				stamp.phase(*w, t);
				timeline.push_back({Mark(*w, 0), Mark(*w, 1)});
				if(t % 128 == 0)
					checkpoints.push_back({copy(*w), stamp, t});
				for(int i : {0, 1})
				{
					bool idle = t < size && t >= std::max(clocks.start[0], clocks.start[1]) && quiet(*w, i, path[t][i]);
					if(idle && start[i] < 0)
						start[i] = t;
					if(!idle && start[i] >= 0)
					{
						if(t - start[i] >= 2)
							spans.push_back({start[i], t, i});
						start[i] = -1;
					}
				}
				if(t < size)
				{
					applyTick(*w, path[t]);
					++s.sim;
				}
			}
			for(int i : {0, 1})
				if(!(stamp.start[i] == clocks.start[i] && stamp.finish[i] == clocks.finish[i]))
					return {};
			s.spans = (int)spans.size();
			auto test = [&](Cut cut) {
				if(root.run->stop())
					return false;
				++s.trials;
				int lo = std::min(cut.a, cut.b), hi = std::max(cut.a, cut.b);
				auto &cp = checkpoints[lo / 128];
				reset(*w, *cp.w);
				auto trial = cp.clock;
				int stop = int(path.size()) - cut.n;
				for(int t = cp.t; t < stop; t++)
				{
					const int x = t + (t >= cut.a ? cut.n : 0), y = t + (t >= cut.b ? cut.n : 0);
					Pair move{path[x][0], path[y][1]};
					applyTick(*w, move);
					++s.sim;
					if(w->invalid || !tee(*w, 0) || !tee(*w, 1))
						return false;
					if(t >= lo && t <= hi && (!timeline[x + 1][0].follows(*w, 0) || !timeline[y + 1][1].follows(*w, 1)))
						return false;
					trial.phase(*w, t + 1);
					if(t == hi)
						++s.verified;
					if(trial.both() && t + 1 != stop)
						return false;
				}
				if(!trial.both())
					return false;
				for(int i : {0, 1})
					if(trial.start[i] != clocks.start[i] || trial.finish[i] != clocks.finish[i] - cut.n)
						return false;
				for(int t = lo; t < stop; t++)
				{
					if(t >= cut.a)
						path[t][0] = path[t + cut.n][0];
					if(t >= cut.b)
						path[t][1] = path[t + cut.n][1];
				}
				path.resize(stop);
				clocks = trial;
				++s.accepted;
				s.saved += cut.n;

				return true;
			};
			// Process edits backwards so every checkpoint before the new cut is still exact.
			int bound = size;
			for(int j = s.spans - 1; j >= 1 && timeSince(begin) < seconds && !root.run->stop(); --j)
			{
				Idle b = spans[j];
				b.end = std::min(b.end, bound);
				if(b.size() < 1)
					continue;
				for(int k = j - 1; k >= 0 && timeSince(begin) < seconds && !root.run->stop(); --k)
				{
					Idle a = spans[k];
					a.end = std::min(a.end, bound);
					if(b.begin - a.end > 450)
						break;
					if(a.actor == b.actor || a.size() < 1)
						continue;
					const int count = std::min(a.size(), b.size());
					bool won = false;
					for(int n = count; n > 0; n = n > 10 ? n - std::max(1, n / 5) : n - 1)
					{
						const int x = a.end - n, y = std::max(x, b.begin);
						if(test(a.actor == 0 ? Cut{x, y, n} : Cut{y, x, n}))
						{
							bound = x;
							won = true;
							break;
						}
						if(timeSince(begin) >= seconds || root.run->stop())
							break;
					}
					if(won)
						break;
				}
			}
			return s;
		}
	}

	struct RaceClock
	{
		int start = -1, finish = -1, real = -1;
		bool operator==(const RaceClock &) const = default;
	};
	using Clocks = std::array<RaceClock, MaxPlayers>;
	using Journal = std::vector<Commands>;

	inline bool observe(Duo::World &w, Clocks &times)
	{
		bool done = true;
		for(int n = 0; n < w.run->count; ++n)
		{
			auto &clock = times[n];
			Duo::phase(w, *w.GetCharacterById(w.run->cid(n)), clock.start, clock.finish, clock.real);
			done &= clock.finish > 0;
		}
		return done;
	}
	inline Travel::Progress pairClock(const RunContext &job, const Clocks &times)
	{
		Travel::Progress stamp;
		for(int i : {0, 1})
		{
			auto &c = times[job.pair[i]];
			stamp.start[i] = c.start;
			stamp.finish[i] = c.finish;
			stamp.real[i] = c.real;
		}
		return stamp;
	}
	inline float remaining(Duo::World &w, const Route::Field &f, const Clocks &times)
	{
		float d = 0;
		for(int i = 0; i < w.run->count; ++i)
			if(times[i].finish < 0)
				d = std::max(d, std::max(1.f, f.metric(w.GetCharacterById(w.run->cid(i))->Core()->m_Pos).d));
		return d;
	}

	// A run starts with no supplied inputs. Detect a launch only on a matching
	// approach to Start. Otherwise use the general joint search from the snapshot.
	inline Path approach(Duo::World &root, const Route::Field &f)
	{
		auto &job = *root.run;
		if(job.context.TargetValid || job.context.pCustomFinishGrid || !job.requireStart)
			return {};
		auto l = discover(f, *root.Collision(), Duo::pos(root, 1));
		if(!l.axis || job.stop())
			return {};
		Approach::Launch launch{job};
		int pivot = 0;
		auto lead = launch.prepare(root, l, f, pivot);
		Path path;
		if(!lead.empty() && !job.stop(launch.expansions))
			path = launch.couple(root, lead, pivot);
		job.expanded += launch.expansions;
		if(path.empty() || job.stop())
			return {};
		auto w = Duo::copy(root);
		// A movement copied from the leader must keep the follower's counters.
		Travel::Progress clock;
		clock.observe(*w);
		for(auto &frame : path)
		{
			Approach::advancePair(*w, frame);
			if(w->invalid)
				return {};
			clock.observe(*w);
		}
		if(clock.flags() != 12)
			return {};
		Route::Field local = f;
		auto tail = Route::toMouth(*w, local, l);
		if(w->invalid || !Route::arrived(*w, local, l))
			return {};
		path.insert(path.end(), tail.begin(), tail.end());
		return path;
	}

	inline SPfRaceFrame sample(CCharacter &character, const Input &input)
	{
		const auto &c = *character.Core();
		return {input, c.m_Pos, c.m_Vel, c.m_HookPos, c.m_HookState, c.m_ActiveWeapon, character.m_FreezeTime};
	}

	// Rebuild from the untouched snapshot. No search checkpoints, hook estimates
	// or inferred weapon changes are used to populate the exported tracks.
	inline bool replay(const Duo::World &root, const Journal &commands, Clocks &times,
		std::vector<SPfRaceTrack> &tracks, PfChunkResult &result, Duo::World *expected)
	{
		auto w = Duo::copy(root);
		const auto &job = *root.run;
		if(w->invalid || commands.size() > 2000000)
			return false;
		times = {};
		tracks.resize(job.count);
		for(int i = 0; i < job.count; ++i)
		{
			auto &track = tracks[i];
			auto &ch = *w->GetCharacterById(job.cid(i));
			track.m_Slot = job.context.m_vParticipants[i].m_Slot;
			for(int k = 0; k < NUM_WEAPONS; ++k)
				if(ch.GetWeaponGot(k))
					track.m_WeaponMask |= 1 << k;
			track.m_Start = sample(ch, ch.GetLatestInput());
			track.m_vFrames.reserve(commands.size());
		}
		result.traj.reserve(commands.size() + 1);
		result.inputs.reserve(commands.size());
		result.traj.push_back(tracks.front().m_Start.m_Pos);
		int hook = tracks.front().m_Start.m_HookState;
		bool complete = observe(*w, times);
		for(const auto &frame : commands)
		{
			if(complete || (!expected && job.cancelled()))
				return false;
			Duo::tickAll(*w, frame);
			if(w->invalid)
				return false;
			complete = observe(*w, times);
			for(int i = 0; i < job.count; ++i)
			{
				auto &ch = *w->GetCharacterById(job.cid(i));
				tracks[i].m_vFrames.push_back(sample(ch, frame[i]));
			}
			const auto &main = tracks.front().m_vFrames.back();
			result.inputs.push_back(frame[0]);
			result.traj.push_back(main.m_Pos);
			if(main.m_HookState == HOOK_GRABBED && hook != HOOK_GRABBED)
				result.hookSegs.push_back({main.m_Pos, main.m_HookPos});
			hook = main.m_HookState;
			result.freezeTicks += main.m_FreezeTime > 0;
		}
		auto &ch = *w->GetCharacterById(job.cid(0));
		const auto &c = *ch.Core();
		result.reachedFinish = complete;
		result.ticksSimulated = int(commands.size());
		result.endPos = c.m_Pos;
		result.endVel = c.m_Vel;
		result.endHookState = c.m_HookState;
		result.endHookPos = c.m_HookPos;
		result.endHookDir = c.m_HookDir;
		result.endHookTick = c.m_HookTick;
		result.endJumped = c.m_Jumped;
		result.endJumpedTotal = c.m_JumpedTotal;
		result.endFreezeTime = ch.m_FreezeTime;
		if(expected)
		{
			if(w->GameTick() != expected->GameTick())
				return false;
			for(int i = 0; i < job.count; ++i)
			{
				auto &a = *w->GetCharacterById(job.cid(i));
				auto &b = *expected->GetCharacterById(job.cid(i));
				const auto &x = *a.Core(), &y = *b.Core();
				if(x.m_Pos != y.m_Pos || x.m_Vel != y.m_Vel || x.m_HookState != y.m_HookState || x.m_HookPos != y.m_HookPos ||
					x.HookedPlayer() != y.HookedPlayer() || x.m_JumpedTotal != y.m_JumpedTotal || x.m_ActiveWeapon != y.m_ActiveWeapon ||
					a.GetAttackTick() != b.GetAttackTick() || a.GetReloadTimer() != b.GetReloadTimer() || a.m_FreezeTime != b.m_FreezeTime)
					return false;
			}
		}
		return true;
	}

	// Pick the least advanced unfinished players. Keep their slot order stable.
	// A finished partner can wait when the group has an odd number of players.
	inline void selectPair(Duo::World &w, const Route::Field &f, const Clocks &times, int rotation)
	{
		auto &job = *w.run;
		std::array<int, MaxPlayers> ids{};
		std::iota(ids.begin(), ids.end(), 0);
		auto rank = [&](int i) { return times[i].finish > 0 ? -1.f : f.metric(w.GetCharacterById(job.cid(i))->Core()->m_Pos).d; };
		std::stable_sort(ids.begin(), ids.begin() + job.count, [&](int a, int b) { return rank(a) > rank(b); });
		int a = ids[0], b = ids[1 + rotation % (job.count - 1)];
		job.pair = {std::min(a, b), std::max(a, b)};
	}
} // namespace PfDDrace

bool CBotNet::PfRunDDraceSearch(PfAStarRunContext &Context, PfChunkResult &Result, std::vector<SPfRaceTrack> &vTracks)
{
	using namespace PfDDrace;
	Result = {};
	vTracks.clear();
	Context.GoalIdx = -1;
	const auto &players = Context.m_vParticipants;
	if(Context.ExactGoal || Context.LivePrefix || !Context.pBaseWorld || !Context.pDataMutex || !Context.pExpandCount ||
		!Context.pBestH || !Context.pRootH || players.size() < 2 || players.size() > MaxPlayers || players.front().m_Slot != 0 ||
		players.front().m_ClientId != Context.LocalID || Context.pBaseWorld->GameTick() != Context.SimStartTick ||
		Context.SimStartTick < 0 || Context.SimStartTick > INT_MAX - 2001000 || PfOrdinary::Cancelled(Context))
		return false;
	std::array<bool, MAX_CLIENTS> seen{};
	int previous = -1;
	for(const auto &player : players)
	{
		int id = player.m_ClientId;
		if(player.m_Slot <= previous || player.m_Slot >= MAX_DUMMIES || id < 0 || id >= MAX_CLIENTS || seen[id] || !Context.pBaseWorld->GetCharacterById(id))
			return false;
		seen[id] = true;
		previous = player.m_Slot;
	}
	RunContext job(Context);
	auto root = std::make_unique<Duo::World>();
	root->run = &job;
	if(!root->CopyWorldForSimulation(*Context.pBaseWorld))
		return false;
	auto *map = root->Collision();
	if(!map || map->GetWidth() <= 0 || map->GetHeight() <= 0 || map->GetWidth() > INT_MAX / map->GetHeight() ||
		Context.MapWidth != map->GetWidth() || Context.MapHeight != map->GetHeight())
		return false;
	for(auto &player : players)
		if(!Duo::allowed(*root, root->GetCharacterById(player.m_ClientId)))
			return false;
	Route::Field field(*map, job);
	if(job.stop())
		return false;
	Clocks times{};
	bool done = observe(*root, times);
	float total = remaining(*root, field, times);
	if(total >= Route::INF * .5f)
		return false;
	Journal commands;
	auto current = Duo::copy(*root);
	auto info = [&](int tick, float distance, const Clocks &clocks, int expanded) {
		{
			std::lock_guard<std::mutex> lock(*Context.pDataMutex);
			*Context.pRootH = total;
			*Context.pExpandCount = expanded;
			Context.pBestH->store(distance, std::memory_order_relaxed);
		}
		if(!Context.InfoRunId)
			return;
		SPfUiStats stats;
		stats.RunId = Context.InfoRunId;
		stats.Expansions = expanded;
		stats.Nodes = job.nodes + 1;
		PfOrdinary::SMotion end{};
		end.m_Tick = tick;
		end.m_Start = -1;
		end.m_RaceFinish = -1;
		bool finished = true;
		int longest = -1;
		for(int i = 0; i < job.count; ++i)
		{
			const auto &t = clocks[i];
			finished &= t.real > 0;
			if(t.start < 0)
				continue;
			int race = (t.real > 0 ? t.real : tick + 1) - t.start;
			if(race > longest)
			{
				longest = race;
				end.m_Start = t.start;
				end.m_RaceFinish = t.real;
			}
		}
		PfOrdinary::RouteInfo(stats, end, true, distance == 0, total, distance);
		stats.ReachedFinish = finished;
		stats.MemoryBytes = stats.RawMemoryBytes = PfInfoRetainedBytes(false) + commands.capacity() * sizeof(Commands) +
							   field.dist.size() * (sizeof(float) + sizeof(int) + 5) + root->SimulationMemoryUsageComparedTo(*Context.pBaseWorld) + current->SimulationMemoryUsageComparedTo(*Context.pBaseWorld);
		PfInfoPublish(false, stats);
	};
	info(0, total, times, 0);
	auto append = [&](const Path &path) {
		if(commands.size() + path.size() > 2000000)
			return false;
		for(const auto &p : path)
		{
			if(done)
				break;
			commands.push_back(Duo::expand(*current, p));
			Duo::tickAll(*current, commands.back());
			if(current->invalid)
				return false;
			done = observe(*current, times);
		}
		return true;
	};
	if(!done && job.count == 2)
	{
		auto launch = approach(*root, field);
		if(!append(launch))
			return false;
	}
	auto previewAt = Clock::now();
	int stalled = 0;
	for(int pass = 0; !done && !job.stop() && pass < (job.count == 2 ? 1 : 1200); ++pass)
	{
		if(job.count > 2)
			selectPair(*current, field, times, stalled);
		Route::Stat stat{job};
		Travel::Planner planner{field, stat, job.limit()};
		planner.budget = 260;
		planner.progress = [&](const Travel::Output &out) {
			if(Clock::now() < previewAt || job.stop(stat.exp))
				return;
			auto projected = times;
			for(int i : {0, 1})
				projected[job.pair[i]] = {out.clocks.start[i], out.clocks.finish[i], out.clocks.real[i]};
			float d = out.dist;
			for(int i = 0; i < job.count; ++i)
				if(i != job.pair[0] && i != job.pair[1] && times[i].finish < 0)
					d = std::max(d, std::max(1.f, field.metric(current->GetCharacterById(job.cid(i))->Core()->m_Pos).d));
			info(int(commands.size() + out.path.size()), d, projected, job.expanded + stat.exp);
			if(Context.LegacyPreview && commands.size() + out.path.size() <= 2000000)
			{
				Journal preview = commands;
				for(const auto &p : out.path)
					preview.push_back(Duo::expand(*current, p));
				auto tracks = std::make_shared<std::vector<SPfRaceTrack>>();
				PfChunkResult partial;
				if(replay(*root, preview, projected, *tracks, partial, nullptr))
				{
					std::lock_guard<std::mutex> lock(*Context.pDataMutex);
					m_PfVPath = std::move(partial.traj);
					m_PfVHookSegs = std::move(partial.hookSegs);
					m_pPfRaceTracks = std::move(tracks);
				}
			}
			previewAt = Clock::now() + std::chrono::milliseconds(750);
		};
		auto part = planner.solve(*current, job.count == 2 ? 1200 : 3, pairClock(job, times));
		job.expanded += stat.exp;
		if(part.path.empty())
		{
			if(++stalled >= job.count - 1)
				break;
			continue;
		}
		stalled = 0;
		if(!append(part.path) || !pairClock(job, times).sameClocks(part.clocks))
			return false;
	}
	if(job.failed || (!done && commands.empty()))
		return false;
	if(done && job.count == 2 && !job.stop() && Context.Effort > 0)
	{
		Path path;
		path.reserve(commands.size());
		for(const auto &frame : commands)
			path.push_back({frame[0], frame[1]});
		Duo::Times clocks = pairClock(job, times);
		for(int n = 0; n < 1 + std::clamp(Context.Effort, 1, 5) && !job.stop(); ++n)
			if(!Overlap::compress(*root, path, clocks, 5.).accepted)
				break;
		if(path.size() < commands.size())
		{
			commands.clear();
			times = {};
			current = Duo::copy(*root);
			done = observe(*current, times);
			if(!append(path) || !done || !pairClock(job, times).sameClocks(clocks))
				return false;
		}
	}
	PfChunkResult verified;
	std::vector<SPfRaceTrack> tracks;
	Clocks confirmed{};
	if(!replay(*root, commands, confirmed, tracks, verified, current.get()) || confirmed != times || verified.reachedFinish != done || job.failed)
		return false;
	info(int(commands.size()), remaining(*current, field, confirmed), confirmed, job.expanded);
	Result = std::move(verified);
	vTracks = std::move(tracks);
	return done;
}

#endif // GAME_CLIENT_COMPONENTS_KINETIX_PATHFINDER_PATHFINDER_DDRACE_H
