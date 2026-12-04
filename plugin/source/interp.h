// Snapshot buffer + interpolation for one remote player. Pure math, no game calls.
//
// Each remote player is shown `delayMs` in the past so there are (usually) two snapshots
// around the render time; position uses a Hermite curve through both positions and both
// velocities, so speed is continuous and there are no corners at packet boundaries.
// If packets stop, we extrapolate along the last velocity for up to kMaxExtrapolateMs.
#pragma once
#include <cmath>
#include <deque>
#include "protocol.h"

namespace coop
{
	struct V3
	{
		float x = 0, y = 0, z = 0;
		V3() = default;
		V3(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}
		explicit V3(const float* f) : x(f[0]), y(f[1]), z(f[2]) {}
		V3 operator+(const V3& o) const { return { x + o.x, y + o.y, z + o.z }; }
		V3 operator-(const V3& o) const { return { x - o.x, y - o.y, z - o.z }; }
		V3 operator*(float k) const { return { x * k, y * k, z * k }; }
		float Len() const { return std::sqrt(x * x + y * y + z * z); }
		float Len2D() const { return std::sqrt(x * x + y * y); }
	};

	struct Q4
	{
		float x = 0, y = 0, z = 0, w = 1;
		Q4() = default;
		explicit Q4(const float* f) : x(f[0]), y(f[1]), z(f[2]), w(f[3]) {}
	};

	inline Q4 Slerp(Q4 a, Q4 b, float t)
	{
		float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
		if (d < 0) { b.x = -b.x; b.y = -b.y; b.z = -b.z; b.w = -b.w; d = -d; } // shortest path
		float k0, k1;
		if (d > 0.9995f) { k0 = 1 - t; k1 = t; } // nearly equal: lerp
		else
		{
			float th = std::acos(d), s = std::sin(th);
			k0 = std::sin((1 - t) * th) / s; k1 = std::sin(t * th) / s;
		}
		Q4 r; r.x = a.x * k0 + b.x * k1; r.y = a.y * k0 + b.y * k1; r.z = a.z * k0 + b.z * k1; r.w = a.w * k0 + b.w * k1;
		float n = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
		if (n > 0) { r.x /= n; r.y /= n; r.z /= n; r.w /= n; }
		return r;
	}

	inline float WrapDeg(float a) { while (a > 180) a -= 360; while (a < -180) a += 360; return a; }
	inline float LerpAngleDeg(float a, float b, float t) { return a + WrapDeg(b - a) * t; }

	struct Sample
	{
		V3 pos, vel;
		float heading = 0;
		Q4 carQuat;
		V3 carVel;
		const PlayerState* latest = nullptr; // flags, model, colours etc. come from the newest snapshot
		float extrapolatedMs = 0;              // >0 when we've run past the newest snapshot
		float bufferMs = 0;                    // how far ahead of render time the newest snapshot is
	};

	class Interpolator
	{
	public:
		static constexpr float kMaxExtrapolateMs = 250.f;

		void Push(const PlayerState& s, double localNowMs)
		{
			// one-way clock offset (their clock -> ours). Take new minimums immediately (less lag),
			// drift upward slowly (latency got worse) so the render time doesn't jump around.
			double sample = localNowMs - double(s.timeMs);
			if (!m_hasOffset || sample < m_offset) m_offset = sample;
			else m_offset += (sample - m_offset) * 0.02;
			m_hasOffset = true;

			// insert sorted by sender time, drop duplicates/very late packets
			if (!m_buf.empty() && s.timeMs <= m_buf.front().timeMs) return;
			auto it = m_buf.end();
			while (it != m_buf.begin() && std::prev(it)->timeMs > s.timeMs) --it;
			if (it != m_buf.begin() && std::prev(it)->timeMs == s.timeMs) return;
			m_buf.insert(it, s);
			while (m_buf.size() > 64) m_buf.pop_front();
		}

		bool Empty() const { return m_buf.empty(); }
		const PlayerState& Newest() const { return m_buf.back(); }

		bool Get(double localNowMs, float delayMs, Sample& out)
		{
			if (m_buf.empty()) return false;
			double renderT = localNowMs - m_offset - delayMs; // in sender's clock

			// drop snapshots we no longer need (keep one before renderT)
			while (m_buf.size() > 2 && double(m_buf[1].timeMs) <= renderT) m_buf.pop_front();

			const PlayerState& newest = m_buf.back();
			out.latest = &newest;
			out.bufferMs = float(double(newest.timeMs) - renderT);

			if (m_buf.size() == 1 || renderT >= double(newest.timeMs))
			{
				// past the end: extrapolate along last velocity (bounded), then hold
				float ahead = float(renderT - double(newest.timeMs));
				if (ahead < 0) ahead = 0;
				out.extrapolatedMs = ahead;
				float t = (ahead > kMaxExtrapolateMs ? kMaxExtrapolateMs : ahead) / 1000.f;
				out.pos = V3(newest.pos) + V3(newest.vel) * t;
				out.vel = V3(newest.vel);
				out.heading = newest.heading;
				out.carQuat = Q4(newest.carQuat);
				out.carVel = V3(newest.carVel);
				if (newest.flags & SF_DRIVING) out.pos = V3(newest.pos) + V3(newest.carVel) * t;
				return true;
			}

			if (renderT < double(m_buf.front().timeMs)) renderT = double(m_buf.front().timeMs); // not enough history yet
			size_t i = 0;
			while (i + 1 < m_buf.size() && double(m_buf[i + 1].timeMs) < renderT) i++;
			const PlayerState& a = m_buf[i];
			const PlayerState& b = m_buf[i + 1];
			float span = float(b.timeMs - a.timeMs) / 1000.f; // seconds
			float t = span > 0 ? float((renderT - double(a.timeMs)) / 1000.0) / span : 1.f;
			if (t < 0) t = 0; if (t > 1) t = 1;

			bool driving = (b.flags & SF_DRIVING) && (a.flags & SF_DRIVING);
			V3 va = driving ? V3(a.carVel) : V3(a.vel), vb = driving ? V3(b.carVel) : V3(b.vel);
			out.pos = Hermite(V3(a.pos), va, V3(b.pos), vb, span, t);
			out.vel = va * (1 - t) + vb * t;
			out.heading = LerpAngleDeg(a.heading, b.heading, t);
			out.carQuat = driving ? Slerp(Q4(a.carQuat), Q4(b.carQuat), t) : Q4(b.carQuat);
			out.carVel = V3(a.carVel) * (1 - t) + V3(b.carVel) * t;
			out.extrapolatedMs = 0;
			return true;
		}

		void Clear() { m_buf.clear(); m_hasOffset = false; }

	private:
		static V3 Hermite(V3 p0, V3 v0, V3 p1, V3 v1, float span, float t)
		{
			// if the velocities disagree wildly with the displacement (teleport, respawn), fall back to lerp
			V3 d = p1 - p0;
			if (span <= 0 || d.Len() > 50.f) return p0 + d * t;
			float t2 = t * t, t3 = t2 * t;
			float h00 = 2 * t3 - 3 * t2 + 1, h10 = t3 - 2 * t2 + t, h01 = -2 * t3 + 3 * t2, h11 = t3 - t2;
			return p0 * h00 + v0 * (h10 * span) + p1 * h01 + v1 * (h11 * span);
		}

		std::deque<PlayerState> m_buf;
		double m_offset = 0;
		bool m_hasOffset = false;
	};
}
